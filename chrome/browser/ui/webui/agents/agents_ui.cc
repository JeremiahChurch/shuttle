// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/ui/webui/agents/agents_ui.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/memory/weak_ptr.h"
#include "base/path_service.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/thread_pool.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "chrome/browser/autocomplete/autocomplete_classifier_factory.h"
#include "chrome/browser/autocomplete/chrome_autocomplete_provider_client.h"
#include "chrome/browser/autocomplete/chrome_autocomplete_scheme_classifier.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/shuttle/agent_usage.h"
#include "chrome/browser/shuttle/mcp_tools.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "chrome/browser/shuttle/shuttle_service.h"
#include "chrome/browser/shuttle/update_checker.h"
#include "chrome/browser/ui/browser_window/public/global_browser_collection.h"
#include "chrome/browser/ui/dialogs/browser_dialogs.h"
#include "chrome/browser/ui/webui/theme_source.h"
#include "chrome/common/chrome_paths.h"
#include "chrome/grit/agents_resources.h"
#include "chrome/grit/agents_resources_map.h"
#include "components/omnibox/browser/autocomplete_classifier.h"
#include "components/omnibox/browser/autocomplete_controller.h"
#include "components/omnibox/browser/autocomplete_match.h"
#include "content/public/browser/favicon_status.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/url_data_source.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_ui.h"
#include "content/public/browser/web_ui_data_source.h"
#include "content/public/browser/web_ui_message_handler.h"
#include "content/public/common/url_constants.h"
#include "services/network/public/mojom/content_security_policy.mojom.h"
#include "ui/base/webui/web_ui_util.h"
#include "ui/gfx/image/image.h"
#include "ui/webui/webui_util.h"
#include "url/gurl.h"

namespace shuttle {

namespace {

// chrome://agents stops sampling resource usage this long after its last
// request (it asks every few seconds while visible).
constexpr base::TimeDelta kUsageIdleTimeout = base::Seconds(10);

// The MCP endpoint of this browser, from the port the remote debugging server
// wrote to DevToolsActivePort (9222 unless taken). Empty if unknown.
std::string ReadMcpUrl() {
  base::FilePath user_data;
  std::string contents;
  if (!base::PathService::Get(chrome::DIR_USER_DATA, &user_data) ||
      !base::ReadFileToStringWithMaxSize(
          user_data.AppendASCII("DevToolsActivePort"), &contents, 4096)) {
    return std::string();
  }
  std::string_view first_line =
      std::string_view(contents).substr(0, contents.find('\n'));
  int port = 0;
  if (!base::StringToInt(base::TrimWhitespaceASCII(first_line, base::TRIM_ALL),
                         &port) ||
      port <= 0 || port > 65535) {
    return std::string();
  }
  return "http://127.0.0.1:" + base::NumberToString(port) + "/mcp";
}

class AgentsHandler : public content::WebUIMessageHandler,
                      public AutocompleteController::Observer {
 public:
  AgentsHandler() = default;
  AgentsHandler(const AgentsHandler&) = delete;
  AgentsHandler& operator=(const AgentsHandler&) = delete;
  ~AgentsHandler() override {
    if (autocomplete_) {
      autocomplete_->RemoveObserver(this);
    }
  }

  // content::WebUIMessageHandler:
  void RegisterMessages() override {
    web_ui()->RegisterMessageCallback(
        "queryAgentAutocomplete",
        base::BindRepeating(&AgentsHandler::HandleQueryAutocomplete,
                            base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "stopAgentAutocomplete",
        base::BindRepeating(&AgentsHandler::HandleStopAutocomplete,
                            base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "callTool", base::BindRepeating(&AgentsHandler::HandleCallTool,
                                        base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "openTab", base::BindRepeating(&AgentsHandler::HandleOpenTab,
                                       base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "getMcpUrl", base::BindRepeating(&AgentsHandler::HandleGetMcpUrl,
                                         base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "getUsage", base::BindRepeating(&AgentsHandler::HandleGetUsage,
                                        base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "openTaskManager",
        base::BindRepeating(&AgentsHandler::HandleOpenTaskManager,
                            base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "getFavicons", base::BindRepeating(&AgentsHandler::HandleGetFavicons,
                                           base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "showTab", base::BindRepeating(&AgentsHandler::HandleShowTab,
                                       base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "getUpdateStatus",
        base::BindRepeating(&AgentsHandler::HandleGetUpdateStatus,
                            base::Unretained(this)));
    web_ui()->RegisterMessageCallback(
        "dismissUpdate", base::BindRepeating(&AgentsHandler::HandleDismissUpdate,
                                             base::Unretained(this)));
  }

 private:
  ShuttleService* service() {
    return ShuttleService::Get(Profile::FromWebUI(web_ui()));
  }

  // Rejects with `message` (shown by the page).
  void Reject(const base::Value& callback_id, const std::string& message) {
    RejectJavascriptCallback(callback_id, base::Value(message));
  }

  // [callbackId, toolName, args]: runs an MCP tool; resolves with its
  // structured result, rejects with its error text.
  void HandleCallTool(const base::ListValue& args) {
    AllowJavascript();
    const base::Value& callback_id = args[0];
    const std::string* name = args.size() > 1 ? args[1].GetIfString() : nullptr;
    const base::DictValue* tool_args =
        args.size() > 2 ? args[2].GetIfDict() : nullptr;
    ShuttleService* agents = service();
    if (!name || !agents) {
      Reject(callback_id, "Agents are not available");
      return;
    }
    for (const Tool& tool : GetTools()) {
      if (tool.name != *name) {
        continue;
      }
      ToolContext context;
      context.service = agents;
      base::DictValue run_args =
          tool_args ? tool_args->Clone() : base::DictValue();
      tool.run(context, run_args,
               base::BindOnce(&AgentsHandler::OnToolDone,
                              weak_factory_.GetWeakPtr(), callback_id.Clone()));
      return;
    }
    Reject(callback_id, "Unknown tool: " + *name);
  }

  void OnToolDone(base::Value callback_id, ToolResult result) {
    if (!IsJavascriptAllowed()) {
      return;
    }
    if (result.is_error) {
      std::string message = "Error";
      if (!result.content.empty() && result.content[0].is_dict()) {
        if (const std::string* text =
                result.content[0].GetDict().FindString("text")) {
          message = *text;
        }
      }
      Reject(callback_id, message);
      return;
    }
    ResolveJavascriptCallback(
        callback_id, result.structured_content
                         ? base::Value(std::move(*result.structured_content))
                         : base::Value());
  }

  // [callbackId]: resolves with UpdateChecker::GetStatus().
  void HandleGetUpdateStatus(const base::ListValue& args) {
    if (args.size() != 1 || !args[0].is_string()) {
      return;
    }
    AllowJavascript();
    ShuttleService* agents = service();
    if (!agents) {
      Reject(args[0], "Agents are not available");
      return;
    }
    ResolveJavascriptCallback(args[0], agents->updates().GetStatus());
  }

  // [version]: hides the banner for that version.
  void HandleDismissUpdate(const base::ListValue& args) {
    ShuttleService* agents = service();
    const std::string* version = args.size() ? args[0].GetIfString() : nullptr;
    if (agents && version) {
      agents->updates().Dismiss(*version);
    }
  }

  // [callbackId, agentId, url]: opens a foreground tab as the agent.
  void HandleOpenTab(const base::ListValue& args) {
    AllowJavascript();
    const base::Value& callback_id = args[0];
    const std::string* agent_id =
        args.size() > 1 ? args[1].GetIfString() : nullptr;
    const std::string* url = args.size() > 2 ? args[2].GetIfString() : nullptr;
    ShuttleService* agents = service();
    if (!agent_id || !agents) {
      Reject(callback_id, "Agents are not available");
      return;
    }
    GURL gurl;
    if (url && !url->empty()) {
      AutocompleteMatch match;
      AutocompleteClassifierFactory::GetForProfile(Profile::FromWebUI(web_ui()))
          ->Classify(base::UTF8ToUTF16(*url), false, false,
                     metrics::OmniboxEventProto::OTHER, &match, nullptr);
      gurl = match.destination_url;
      if (!gurl.is_valid() || !gurl.SchemeIsHTTPOrHTTPS()) {
        Reject(callback_id, "Enter an http(s) URL or search");
        return;
      }
    }
    auto contents = agents->sessions().OpenTabForUser(*agent_id, gurl);
    if (!contents.has_value()) {
      Reject(callback_id, contents.error());
      return;
    }
    ResolveJavascriptCallback(callback_id, base::Value());
  }

  // Same providers, ranking, history, and search preferences as the address bar.
  // Only the user WebUI can request these results; they are not an MCP tool.
  void HandleQueryAutocomplete(const base::ListValue& args) {
    AllowJavascript();
    if (args.size() != 2 || !args[0].is_int() || !args[1].is_string()) {
      return;
    }
    StopAutocomplete();
    const std::string& text = args[1].GetString();
    if (args[0].GetInt() < 0 || text.empty() || text.size() > 2048) {
      return;
    }
    if (!autocomplete_) {
      autocomplete_ = std::make_unique<AutocompleteController>(
          std::make_unique<ChromeAutocompleteProviderClient>(
              Profile::FromWebUI(web_ui())),
          AutocompleteControllerConfig{
              .provider_types = AutocompleteClassifier::DefaultOmniboxProviders(),
              .show_iph_matches = false});
      autocomplete_->AddObserver(this);
    }
    autocomplete_request_ = args[0].GetInt();
    AutocompleteInput input(base::UTF8ToUTF16(text),
                            metrics::OmniboxEventProto::OTHER,
                            ChromeAutocompleteSchemeClassifier(
                                Profile::FromWebUI(web_ui())));
    input.set_prevent_inline_autocomplete(true);
    autocomplete_->Start(input);
  }

  void HandleStopAutocomplete(const base::ListValue& args) {
    StopAutocomplete();
  }

  void StopAutocomplete() {
    autocomplete_request_ = -1;
    if (autocomplete_) {
      autocomplete_->Stop(AutocompleteStopReason::kClobbered);
    }
  }

  void OnResultChanged(AutocompleteController* controller,
                       bool default_match_changed) override {
    if (!IsJavascriptAllowed() || autocomplete_request_ < 0) {
      return;
    }
    base::ListValue matches;
    for (const auto& match : controller->result()) {
      // Opening a suggestion always creates a tab in the chosen agent. Never
      // invoke switch-to-tab actions, extension actions, or privileged URLs.
      if (!match.destination_url.is_valid() ||
          !match.destination_url.SchemeIsHTTPOrHTTPS()) {
        continue;
      }
      matches.Append(base::DictValue()
                         .Set("url", match.destination_url.spec())
                         .Set("contents", base::UTF16ToUTF8(match.contents))
                         .Set("description", base::UTF16ToUTF8(match.description)));
      if (matches.size() == 8) {
        break;
      }
    }
    FireWebUIListener("agent-autocomplete-result", autocomplete_request_, matches);
  }

  // [callbackId]: resolves with the MCP endpoint URL ('' if unknown).
  void HandleGetMcpUrl(const base::ListValue& args) {
    AllowJavascript();
    base::ThreadPool::PostTaskAndReplyWithResult(
        FROM_HERE, {base::MayBlock(), base::TaskPriority::USER_VISIBLE},
        base::BindOnce(&ReadMcpUrl),
        base::BindOnce(&AgentsHandler::OnMcpUrl, weak_factory_.GetWeakPtr(),
                       args[0].Clone()));
  }

  void OnMcpUrl(base::Value callback_id, std::string url) {
    if (IsJavascriptAllowed()) {
      ResolveJavascriptCallback(callback_id, base::Value(std::move(url)));
    }
  }

  // [callbackId]: resolves with { sampled, cpuSampled, agents: { id: { memory,
  // cpu, processes } } } (memory in bytes, cpu in percent of one core).
  // Sampling starts with the first call and stops when the page stops asking
  // (hidden, closed): the task manager costs CPU while it refreshes.
  void HandleGetUsage(const base::ListValue& args) {
    AllowJavascript();
    ShuttleService* agents = service();
    if (!agents) {
      Reject(args[0], "Agents are not available");
      return;
    }
    if (!usage_subscription_) {
      usage_subscription_ = agents->usage().Subscribe(nullptr);
    }
    usage_timeout_.Start(FROM_HERE, kUsageIdleTimeout, this,
                         &AgentsHandler::StopMeasuring);
    const AgentUsageService& usage = agents->usage();
    base::DictValue per_agent;
    for (const auto& [id, agent] : usage.agents()) {
      per_agent.Set(
          id, base::DictValue()
                  .Set("memory", static_cast<double>(agent.memory.InBytes()))
                  .Set("cpu", agent.cpu)
                  .Set("processes", agent.processes));
    }
    ResolveJavascriptCallback(
        args[0], base::Value(base::DictValue()
                                 .Set("sampled", usage.has_sample())
                                 .Set("cpuSampled", usage.cpu_ready())
                                 .Set("agents", std::move(per_agent))));
  }

  // []: opens the Task Manager on its Agents tab.
  void HandleOpenTaskManager(const base::ListValue& args) {
    chrome::ShowTaskManagerOnAgentsTab(
        GlobalBrowserCollection::GetInstance()->FindBrowserWithTab(
            web_ui()->GetWebContents()));
  }

  void StopMeasuring() {
    usage_timeout_.Stop();
    usage_subscription_.reset();
  }

  // content::WebUIMessageHandler:
  void OnJavascriptDisallowed() override {
    StopMeasuring();
    StopAutocomplete();
  }

  // [callbackId, targetId]: brings an agent's tab to the front.
  void HandleShowTab(const base::ListValue& args) {
    AllowJavascript();
    const base::Value& callback_id = args[0];
    const std::string* target_id =
        args.size() > 1 ? args[1].GetIfString() : nullptr;
    content::WebContents* contents =
        target_id ? SessionManager::FindTab(*target_id) : nullptr;
    if (!contents || !SessionManager::ShowTab(contents)) {
      Reject(callback_id, "The tab is gone");
      return;
    }
    ResolveJavascriptCallback(callback_id, base::Value());
  }

  // [callbackId, [targetId...]]: resolves with { targetId: data: URL } for
  // the agent tabs whose page has a favicon (from the tab itself: agent tabs
  // aren't all in the favicon database).
  void HandleGetFavicons(const base::ListValue& args) {
    AllowJavascript();
    base::DictValue favicons;
    const base::ListValue* ids =
        args.size() > 1 ? args[1].GetIfList() : nullptr;
    if (!ids) {
      Reject(args[0], "Expected a list of target ids");
      return;
    }
    for (const base::Value& id : *ids) {
      if (!id.is_string()) {
        continue;
      }
      content::WebContents* contents = SessionManager::FindTab(id.GetString());
      content::NavigationEntry* entry =
          contents ? contents->GetController().GetLastCommittedEntry()
                   : nullptr;
      if (!entry || !entry->GetFavicon().valid ||
          entry->GetFavicon().image.IsEmpty()) {
        continue;
      }
      favicons.Set(id.GetString(), webui::GetBitmapDataUrl(
                                       entry->GetFavicon().image.AsBitmap()));
    }
    ResolveJavascriptCallback(args[0], base::Value(std::move(favicons)));
  }

  std::unique_ptr<AgentUsageService::Subscription> usage_subscription_;
  base::OneShotTimer usage_timeout_;
  std::unique_ptr<AutocompleteController> autocomplete_;
  int autocomplete_request_ = -1;
  base::WeakPtrFactory<AgentsHandler> weak_factory_{this};
};

}  // namespace

AgentsUIConfig::AgentsUIConfig()
    : DefaultWebUIConfig(content::kChromeUIScheme, kChromeUIAgentsHost) {}

AgentsUI::AgentsUI(content::WebUI* web_ui) : content::WebUIController(web_ui) {
  web_ui->AddMessageHandler(std::make_unique<AgentsHandler>());
  content::WebUIDataSource* source = content::WebUIDataSource::CreateAndAdd(
      web_ui->GetWebContents()->GetBrowserContext(), kChromeUIAgentsHost);
  webui::SetupWebUIDataSource(source, kAgentsResources, IDR_AGENTS_AGENTS_HTML);
  // The toolbar's product logo (chrome://theme/current-channel-logo).
  content::URLDataSource::Add(Profile::FromWebUI(web_ui),
                              std::make_unique<ThemeSource>(
                                  Profile::FromWebUI(web_ui)));
  // Avatars are https: or data: URLs.
  source->OverrideContentSecurityPolicy(
      network::mojom::CSPDirectiveName::ImgSrc,
      "img-src chrome://resources chrome://theme data: https:;");
}

AgentsUI::~AgentsUI() = default;

}  // namespace shuttle
