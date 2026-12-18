// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license in LICENSE.
#include "chrome/browser/shuttle/native_passkey_controller.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <utility>

#include "base/command_line.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "extensions/browser/process_manager.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/unguessable_token.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "chrome/browser/shuttle/shuttle_service.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface.h"
#include "chrome/browser/ui/browser_window/public/browser_window_interface_iterator.h"
#include "chrome/browser/ui/tabs/tab_strip_model.h"
#include "chrome/browser/ui/toolbar/toolbar_action_view_model.h"
#include "chrome/browser/ui/views/extensions/extension_popup.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_button.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_coordinator.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_delegate_desktop.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_entry_view.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_item_view.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_main_page_view.h"
#include "chrome/browser/ui/views/extensions/extensions_menu_view.h"
#include "chrome/browser/ui/views/extensions/extensions_toolbar_button.h"
#include "chrome/browser/ui/views/extensions/extensions_toolbar_desktop.h"
#include "chrome/browser/ui/views/frame/browser_view.h"
#include "chrome/browser/ui/views/toolbar/toolbar_view.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/navigation_controller.h"
#include "content/public/browser/navigation_entry.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/render_widget_host_view.h"
#include "content/public/browser/render_widget_host.h"
#include "components/input/native_web_keyboard_event.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "crypto/hash.h"
#include "extensions/browser/api/messaging/channel_endpoint.h"
#include "extensions/browser/api/messaging/message_service.h"
#include "extensions/browser/extension_registry.h"
#include "extensions/browser/extension_action_manager.h"
#include "chrome/browser/extensions/extension_view_host.h"
#include "extensions/browser/extension_action.h"
#include "chrome/browser/extensions/extension_action_runner.h"
#include "components/sessions/content/session_tab_helper.h"
#include "extensions/browser/extension_util.h"
#include "extensions/common/api/messaging/message.h"
#include "extensions/common/api/messaging/messaging_endpoint.h"
#include "extensions/common/extension.h"
#include "url/origin.h"
#include "ui/views/controls/button/button_controller.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "ui/base/ime/input_method.h"
#include "ui/base/ime/text_input_client.h"
#include "ui/events/keycodes/keyboard_codes.h"
#include "ui/views/focus/focus_manager.h"
#include "ui/base/base_window.h"

namespace shuttle {
// A refused signing pause must never be detached during profile destruction:
// detaching would resume it. Retain the small guard until process exit.
class NativePasskeyGateClient final : public content::DevToolsAgentHostClient {
 public:
  NativePasskeyGateClient(base::WeakPtr<NativePasskeyController> controller,
                         scoped_refptr<content::DevToolsAgentHost> host)
      : controller_(controller), host_(std::move(host)) {}
  void DispatchProtocolMessage(content::DevToolsAgentHost* host,
                               base::span<const uint8_t> message) override {
    if (controller_) {
      controller_->DispatchProtocolMessage(host, message);
    }
  }
  void AgentHostClosed(content::DevToolsAgentHost* host) override {
    if (controller_) {
      controller_->AgentHostClosed(host);
    }
  }
 private:
  base::WeakPtr<NativePasskeyController> controller_;
  scoped_refptr<content::DevToolsAgentHost> host_;
};
class CeremonyObserver : public content::WebContentsObserver {
 public:
  CeremonyObserver(
      content::WebContents* tab,
      base::RepeatingCallback<void(content::NavigationHandle*)> callback)
      : content::WebContentsObserver(tab), callback_(std::move(callback)) {}
  ~CeremonyObserver() override = default;
  void DidStartNavigation(content::NavigationHandle* navigation) override {
    callback_.Run(navigation);
  }

 private:
  base::RepeatingCallback<void(content::NavigationHandle*)> callback_;
};
namespace {
constexpr char kExtension[] = "aeblfdkhhhdcdjpifhhbdiojplfjncoa";
constexpr char kVersion[] = "8.12.46.29";
using Controllers =
    std::map<content::BrowserContext*, NativePasskeyController*>;
bool& ProtectionLatch() {
  static bool protected_for_process = false;
  return protected_for_process;
}
Controllers& Instances() {
  static base::NoDestructor<Controllers> controllers;
  return *controllers;
}
std::string Text(const base::DictValue& value, std::string_view key) {
  const auto* s = value.FindString(key);
  return s ? *s : std::string();
}
bool ExtensionFrame(content::RenderFrameHost* frame) {
  return frame &&
         frame->GetLastCommittedOrigin().scheme() == "chrome-extension" &&
         frame->GetLastCommittedOrigin().host() == kExtension;
}
bool Background(const extensions::ChannelEndpoint& source) {
  return source.is_for_service_worker() &&
         source.GetWorkerId().extension_id == kExtension;
}
base::DictValue Status(std::string_view status) {
  return base::DictValue().Set("status", status).Set("inspect_only", true);
}
bool SetupMessage(std::string_view operation) {
  return operation == "get-popup-config" ||
      operation == "get-popup-restore-point" ||
      operation == "get-account-list" ||
      operation == "get-accounts-and-vaults-configuration" ||
      operation == "get-active-tab" ||
      operation == "get-app-configuration" ||
      operation == "get-settings-configuration" ||
      operation == "get-biometry-config" ||
      operation == "get-desktop-app-status" ||
      operation == "get-connection-meta" ||
      operation == "get-active-device-enrollment" ||
      operation == "get-activation-hub-tasks" ||
      operation == "get-activation-hub-tooltip-status" ||
      operation == "get-categories" ||
      operation == "get-core-item-details" ||
      operation == "ssh-onboarding-config" ||
      operation == "get-trusted-device-enrollments" ||
      operation == "handle-is-active-account-guest" ||
      operation == "handle-is-active-account-business" ||
      operation == "prompt-migration-enforcement-for-popup" ||
      operation == "remove-security-review-notification" ||
      operation == "get-should-show-new-item-button" ||
      operation == "get-desktop-security-review-eligibility" ||
      operation == "get-security-review-tasks-remaining" ||
      operation == "get-sso-migration-pre-expiry-prompt-for-popup" ||
      operation == "get-outdated-browser-notice-is-dismissed" ||
      operation == "get-review-prompt-status" ||
      operation == "get-contextual-import-dismiss" ||
      operation == "get-import-nudge-dismiss" ||
      operation == "get-import-guide" ||
      operation == "get-viewed-firefox-rich-icons" ||
      operation == "get-ext-session-id" ||
      operation == "get-app-version" ||
      operation == "get-extension-locked" ||
      operation == "get-vault-exclusions" ||
      operation == "get-user-name-for-account" ||
      operation == "can-request-unlock" ||
      operation == "has-pre-registration-flag" ||
      operation == "check-security-review-enabled" ||
      operation == "popup-ready" || operation == "app-ready" ||
      operation == "heartbeat" ||
      operation == "open-unlock-account-screen" ||
      operation == "validate-account-password" ||
      operation == "verify-account-password" ||
      operation == "request-managed-unlock" ||
      operation == "authorize-browser" ||
      operation == "complete-mfa-via-b5-web" ||
      operation == "complete-duo-mfa-authentication" ||
      operation == "continue-offline-reauthentication" ||
      operation == "unlock-with-sso" ||
      operation == "unlock-with-sso-for-onboarding" ||
      operation == "focus-opb-and-close-welcome-page" ||
      operation == "focus-onboarding-page" ||
      operation == "set-popup-restore-point" ||
      operation == "trigger-update-connectivity-status" ||
      operation == "new-log-event";
}
bool AccountSetupFrame(content::RenderFrameHost* frame) {
  if (!frame || frame->GetParent() ||
      frame->GetLastCommittedOrigin().scheme() != "https" ||
      frame->GetLastCommittedOrigin().port() != 443) {
    return false;
  }
  const auto host = frame->GetLastCommittedOrigin().host();
  for (std::string_view domain : {"1password.com", "1password.eu", "1password.ca"}) {
    if (host == domain || base::EndsWith(host, "." + std::string(domain))) {
      return true;
    }
  }
  return false;
}
bool AccountSetupMessage(std::string_view operation) {
  return operation == "b5Ready" || operation == "get-build-number" ||
      operation == "checkExtensionPinStatus" ||
      operation == "b5x-request-session-init" ||
      operation == "b5-sso-complete" || operation == "sign-in-succeeded" ||
      operation == "b5x-credential-hydration" ||
      operation == "open-extension-welcome-page-for-onboarding" ||
      operation == "close-extension-first-sso-tabs" ||
      operation == "check-desktop-app-installation" ||
      operation == "check-desktop-app-sls-status" ||
      operation == "check-extension-can-enroll-desktop-app" ||
      operation == "open-desktop-app-to-setup-account" ||
      operation == "unlock-desktop-app-for-account" ||
      operation == "new-tab-log-event";
}
ExtensionPopup* OwnPopup(Profile* profile) {
  auto* popup = ExtensionPopup::last_popup_for_testing();
  return popup && popup->host() && popup->host()->extension_id() == kExtension &&
      popup->host()->host_contents()->GetBrowserContext() == profile &&
      popup->GetWidget() ? popup : nullptr;
}
ui::TextInputClient* PasswordClient(ExtensionPopup* popup) {
  auto* content_view = popup ? popup->host()->host_contents()->GetRenderWidgetHostView() : nullptr;
  auto* input = popup && popup->GetWidget()->IsActive() && content_view && content_view->HasFocus()
      ? popup->GetWidget()->GetInputMethod() : nullptr;
  auto* client = input ? input->GetTextInputClient() : nullptr;
  return client && client->GetTextInputType() == ui::TEXT_INPUT_TYPE_PASSWORD
      ? client : nullptr;
}
}  // namespace

NativePasskeyController::NativePasskeyController(Profile* profile,
                                                 ShuttleService* service)
    : profile_(profile), service_(service) {
  // One inherited broker connection belongs to the browser instance. Never
  // reinterpret the descriptor number after its first owner closes it.
  static bool transport_claimed = false;
  if (transport_claimed) {
    return;
  }
  transport_claimed = true;
  // Disabled without a private inherited descriptor. The descriptor number
  // is not an authentication token and is useless to a network caller.
  int fd = -1;
  if (!base::StringToInt(
          base::CommandLine::ForCurrentProcess()->GetSwitchValueASCII(
              "shuttle-native-passkey-fd"),
          &fd) ||
      fd < 3) {
    return;
  }
  int type = 0;
  socklen_t length = sizeof(type);
  sockaddr_storage address{};
  socklen_t address_length = sizeof(address);
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) ||
      type != SOCK_SEQPACKET ||
      getpeername(fd, reinterpret_cast<sockaddr*>(&address), &address_length) ||
      address.ss_family != AF_UNIX) {
    return;
  }
  socket_.reset(fcntl(fd, F_DUPFD_CLOEXEC, 3));
  if (!socket_.is_valid()) {
    return;
  }
  close(fd);
  Instances()[profile] = this;
  timer_.Start(FROM_HERE, base::Milliseconds(50), this,
               &NativePasskeyController::Poll);
}
NativePasskeyController::~NativePasskeyController() {
  weak_factory_.InvalidateWeakPtrs();
  if (gate_client_) {
    static base::NoDestructor<std::vector<std::unique_ptr<NativePasskeyGateClient>>> retained;
    retained->push_back(std::move(gate_client_));
    if (action_client_) {
      retained->push_back(std::move(action_client_));
    }
  }
  Instances().erase(profile_);
}
NativePasskeyController* NativePasskeyController::ForContext(
    content::BrowserContext* context) {
  auto it = Instances().find(context);
  return it == Instances().end() ? nullptr : it->second;
}
std::string NativePasskeyController::Version() const {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  return extension ? extension->version().GetString() : std::string();
}
void NativePasskeyController::Opened(
    const extensions::ChannelEndpoint& source,
    const extensions::PortId& port,
    const extensions::MessagingEndpoint& sender,
    const std::string& target,
    extensions::mojom::ChannelType channel_type,
    const std::string& name) {
  if (target != kExtension || sender.extension_id != kExtension ||
      !source.is_for_render_frame() ||
      (channel_type != extensions::mojom::ChannelType::kSendMessage &&
       channel_type != extensions::mojom::ChannelType::kConnect)) {
    return;
  }
  auto* frame = source.GetRenderFrameHost();
  auto* tab = frame ? content::WebContents::FromRenderFrameHost(frame) : nullptr;
  if (!tab) {
    return;
  }
  if (channel_type == extensions::mojom::ChannelType::kConnect) {
    if (!registration_started_ || !RegistrationScope(frame) || !ExtensionFrame(frame) ||
        frame->GetLastCommittedURL().path() != "/inline/notification/notification.html" ||
        name.size() > 512 || !base::StartsWith(name, "passkey-save-prompt/")) return;
    Channel channel;
    channel.document = frame->GetWeakDocumentPtr();
    channel.registration = true;
    registration_prompt_ = frame->GetWeakDocumentPtr();
    channels_.insert_or_assign(port.GetChannelId(), std::move(channel));
    return;
  }
  const bool inventory_ui = frame == tab->GetPrimaryMainFrame() &&
      ExtensionFrame(frame) &&
      (frame->GetLastCommittedURL().path() == "/popup/index.html" ||
       frame->GetLastCommittedURL().path() == "/app/app.html");
  const bool account_setup = AccountSetupScope(frame);
  const bool registration_ui = RegistrationScope(frame) && ExtensionFrame(frame);
  const bool uso = ExtensionFrame(frame) && frame->GetParent() &&
      frame->GetLastCommittedURL().path() ==
          "/inline/universal-sign-on/universal-sign-on.html";
  if ((!inventory_ui && !account_setup && !registration_ui && service_->AgentOfTab(tab).empty()) ||
      (!inventory_ui && !uso && !registration_ui && frame != tab->GetPrimaryMainFrame())) {
    return;
  }
  if (channels_.size() >= 256) {
    Invalidate();
    return;
  }
  Channel channel;
  channel.document = frame->GetWeakDocumentPtr();
  channel.inventory_ui = inventory_ui;
  channel.account_setup = account_setup;
  channel.uso = uso;
  channels_.insert_or_assign(port.GetChannelId(), std::move(channel));
}
bool NativePasskeyController::Enabled() {
  return !Instances().empty();
}
bool NativePasskeyController::Protected() {
  return ProtectionLatch();
}
bool NativePasskeyController::AccountSetupScope(content::RenderFrameHost* frame) const {
  if (invalid_ || ceremony_started_ || !armed_target_.empty() || setup_session_.empty() ||
      !AccountSetupFrame(frame)) {
    return false;
  }
  auto* tab = content::WebContents::FromRenderFrameHost(frame);
  if (!tab || tab->GetBrowserContext() != profile_) return false;
  if (service_->AgentOfTab(tab) == setup_agent_ &&
      SessionManager::SessionOf(tab) == setup_session_) return true;
  if (HumanSetupTab(tab)) {
    for (const auto& authorized : setup_tabs_) {
      if (authorized.get() == tab) return true;
    }
  }
  return false;
}
bool NativePasskeyController::HumanSetupTab(content::WebContents* tab) const {
  return tab && tab->GetBrowserContext() == profile_ &&
      service_->AgentOfTab(tab).empty() && SessionManager::SessionOf(tab).empty();
}
void NativePasskeyController::ExtensionTabCreated(
    const std::string& extension_id, content::WebContents* source,
    content::WebContents* created) {
  if (extension_id != kExtension || invalid_ || ceremony_started_ ||
      !armed_target_.empty() || setup_session_.empty() || !PinnedAdapter() ||
      !WorkerAlive() || !source || source->GetBrowserContext() != profile_ ||
      !HumanSetupTab(created)) return;
  auto* frame = source->GetPrimaryMainFrame();
  const bool prepared = service_->AgentOfTab(source) == setup_agent_ &&
      SessionManager::SessionOf(source) == setup_session_;
  const bool setup_ui = HumanSetupTab(source) && ExtensionFrame(frame) &&
      (frame->GetLastCommittedURL().path() == "/app/app.html" ||
       frame->GetLastCommittedURL().path() == "/popup/index.html");
  if (!prepared && !setup_ui && !AccountSetupScope(frame)) return;
  std::erase_if(setup_tabs_, [](const auto& tab) { return !tab; });
  if (setup_tabs_.size() >= 8) return;
  setup_tabs_.push_back(created->GetWeakPtr());
  VLOG(1) << "native account setup extension-created tab bound=1";
}
base::DictValue NativePasskeyController::Account(const base::DictValue& arguments) {
  const auto action = Text(arguments, "action");
  if (arguments.size() != 5 || Text(arguments, "operation") != "account" ||
      (action != "bind" && action != "reload" && action != "status") ||
      invalid_ || ceremony_started_ || !armed_target_.empty() ||
      setup_session_.empty() || !PinnedAdapter() || !WorkerAlive()) return Status("not_ready");
  auto* owner = SessionManager::FindTab(Text(arguments, "target"));
  if (!owner || owner->GetBrowserContext() != profile_ ||
      service_->AgentOfTab(owner) != setup_agent_ || Text(arguments, "agent") != setup_agent_ ||
      SessionManager::SessionOf(owner) != setup_session_ || Text(arguments, "session") != setup_session_) {
    return Status("ownership_mismatch");
  }
  std::vector<content::WebContents*> candidates;
  content::WebContents* active = nullptr;
  for (auto* browser : GetAllBrowserWindowInterfaces()) {
    auto* strip = browser->GetTabStripModel();
    if (browser->GetProfile() != profile_ || !strip) continue;
    for (int i = 0; i < strip->count(); ++i) {
      auto* tab = strip->GetWebContentsAt(i);
      if (!HumanSetupTab(tab) || !AccountSetupFrame(tab->GetPrimaryMainFrame())) continue;
      candidates.push_back(tab);
      if (tab == strip->GetActiveWebContents() && browser->GetWindow()->IsActive()) {
        if (active) return Status("ambiguous_account_tabs");
        active = tab;
      }
    }
  }
  if (action == "status") {
    return Status("account_checked").Set("candidate_count", static_cast<int>(candidates.size()))
        .Set("recovery_bound", recovery_tab_ && AccountSetupScope(recovery_tab_->GetPrimaryMainFrame()));
  }
  if (action == "bind") {
    auto* tab = active ? active : candidates.size() == 1 ? candidates.front() : nullptr;
    if (!tab) return Status(candidates.empty() ? "account_tab_unavailable" : "ambiguous_account_tabs");
    if (!AccountSetupScope(tab->GetPrimaryMainFrame())) {
      std::erase_if(setup_tabs_, [](const auto& entry) { return !entry; });
      if (setup_tabs_.size() >= 8) return Status("not_ready");
      setup_tabs_.push_back(tab->GetWeakPtr());
    }
    recovery_tab_ = tab->GetWeakPtr();
    return Status("account_bound").Set("candidate_count", static_cast<int>(candidates.size()));
  }
  if (!recovery_tab_ || !HumanSetupTab(recovery_tab_.get()) ||
      !AccountSetupScope(recovery_tab_->GetPrimaryMainFrame())) return Status("account_tab_unavailable");
  auto& navigation = recovery_tab_->GetController();
  const auto* entry = navigation.GetLastCommittedEntry();
  if (!entry || entry->GetHasPostData()) return Status("repost_refused");
  navigation.Reload(content::ReloadType::NORMAL, true);
  return Status("account_reload_requested");
}

bool NativePasskeyController::PromptReplyScope(content::RenderFrameHost* frame) const {
  if (!frame || invalid_ || !ceremony_started_ || !PinnedAdapter() || !WorkerAlive()) return false;
  const auto it = requests_.find(armed_target_);
  auto* tab = SessionManager::FindTab(armed_target_);
  if (it == requests_.end() || !tab || tab->GetBrowserContext() != profile_) return false;
  const auto& request = it->second;
  auto* document = request.document.AsRenderFrameHostIfValid();
  return request.supported && !request.cancelled && !request.consumed &&
      base::TimeTicks::Now() <= request.expires && document &&
      document == tab->GetPrimaryMainFrame() && content::WebContents::FromRenderFrameHost(frame) == tab &&
      service_->AgentOfTab(tab) == armed_agent_ && SessionManager::SessionOf(tab) == armed_session_ &&
      document->GetLastCommittedOrigin().Serialize() == armed_origin_ &&
      (frame == document || (ExtensionFrame(frame) && frame->GetParent() &&
       frame->GetLastCommittedURL().path() == "/inline/universal-sign-on/universal-sign-on.html"));
}
bool NativePasskeyController::RegistrationScope(content::RenderFrameHost* frame) const {
  if (!frame || invalid_ || ceremony_started_ || !armed_target_.empty() ||
      registration_target_.empty() || base::TimeTicks::Now() > registration_expires_ ||
      !PinnedAdapter() || !WorkerAlive()) return false;
  auto* tab = SessionManager::FindTab(registration_target_);
  auto* document = registration_document_.AsRenderFrameHostIfValid();
  if (!tab || !document || tab->GetBrowserContext() != profile_ ||
      document != tab->GetPrimaryMainFrame() ||
      content::WebContents::FromRenderFrameHost(frame) != tab ||
      service_->AgentOfTab(tab) != setup_agent_ || SessionManager::SessionOf(tab) != setup_session_) return false;
  const bool fixture = base::CommandLine::ForCurrentProcess()->HasSwitch("shuttle-native-passkey-fixture");
  return document->GetLastCommittedOrigin().Serialize() ==
      (fixture ? "https://www.webauthn.me" : "https://webauthn.io") &&
      (frame == document || (ExtensionFrame(frame) && frame->GetParent() &&
       frame->GetLastCommittedURL().path() == "/inline/notification/notification.html"));
}
base::DictValue NativePasskeyController::Registration(const base::DictValue& arguments) {
  const auto action = Text(arguments, "action");
  if (invalid_ || ceremony_started_ || !armed_target_.empty() || setup_session_.empty() ||
      !PinnedAdapter() || !WorkerAlive() || Text(arguments,"operation") != "registration") return Status("not_ready");
  auto* tab = SessionManager::FindTab(Text(arguments,"target"));
  if (!tab || tab->GetBrowserContext() != profile_ ||
      Text(arguments,"agent") != setup_agent_ || Text(arguments,"session") != setup_session_ ||
      service_->AgentOfTab(tab) != setup_agent_ || SessionManager::SessionOf(tab) != setup_session_) return Status("ownership_mismatch");
  if (action == "prepare") {
    if (arguments.size() != 7 || !registration_target_.empty() ||
        Text(arguments,"account").size() < 8 || Text(arguments,"account").size() > 128 ||
        Text(arguments,"vault").size() < 8 || Text(arguments,"vault").size() > 128) return Status("registration_refused");
    registration_target_ = Text(arguments,"target");
    registration_account_ = Text(arguments,"account");
    registration_vault_ = Text(arguments,"vault");
    registration_document_ = tab->GetPrimaryMainFrame()->GetWeakDocumentPtr();
    registration_expires_ = base::TimeTicks::Now() + base::Minutes(5);
    if (!RegistrationScope(tab->GetPrimaryMainFrame())) {
      registration_target_.clear();
      return Status("origin_mismatch");
    }
    return Status("registration_prepared");
  }
  if (arguments.size() != 5 || !RegistrationScope(tab->GetPrimaryMainFrame())) return Status("registration_refused");
  if (action == "status") {
    return Status("registration_checked").Set("started",registration_started_)
        .Set("prompt_bound",registration_prompt_.AsRenderFrameHostIfValid() != nullptr)
        .Set("saved",registration_saved_).Set("completed",registration_completed_)
        .Set("default_vault_matches",registration_default_vault_matches_)
        .Set("ui_state",registration_ui_state_);
  }
  auto* frame = registration_prompt_.AsRenderFrameHostIfValid();
  if (!frame || !RegistrationScope(frame) || registration_saved_) return Status("registration_ui_unavailable");
  std::u16string script;
  if (action == "open-vault-menu") {
    script = u"(()=>{const r=document.querySelector('[data-testid=save-passkey]');const b=r?.querySelector('button[aria-haspopup]');if(!b)return 'vault_menu_unavailable';b.click();return 'vault_menu_opened';})()";
  } else if (action == "select-agent-vault") {
    script = u"(()=>{const n=[...document.querySelectorAll('button,[role=option],[role=menuitem]')].filter(e=>e.getClientRects().length&&e.textContent.trim()==='Agent Logins');if(n.length!==1)return 'agent_vault_option_unavailable';n[0].click();return 'agent_vault_selected';})()";
  } else if (action == "save") {
    script = u"(()=>{const b=document.querySelector('[data-testid=save-new-vault-item]');if(!b||b.disabled)return 'save_unavailable';b.click();return 'save_clicked';})()";
  } else return Status("registration_refused");
  registration_ui_state_ = "pending";
  frame->ExecuteJavaScriptInIsolatedWorld(script,
      base::BindOnce([](base::WeakPtr<NativePasskeyController> self, base::Value value) {
        if (!self) return;
        const auto* text = value.GetIfString();
        self->registration_ui_state_ = text &&
            (*text == "vault_menu_unavailable" || *text == "vault_menu_opened" ||
             *text == "agent_vault_option_unavailable" || *text == "agent_vault_selected" ||
             *text == "save_unavailable" || *text == "save_clicked") ? *text : "ui_failed";
      },weak_factory_.GetWeakPtr()),ISOLATED_WORLD_ID_CHROME_INTERNAL);
  return Status("registration_ui_pending");
}
bool NativePasskeyController::PinnedAdapter() const {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  return adapter_verified_ && extension && (Version() == kVersion || Version() == "8.12.44.33") &&
         extension->path() == verified_path_;
}
void NativePasskeyController::VerifyAdapter() {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  if (!extension || (Version() != kVersion && Version() != "8.12.44.33") || adapter_verifying_ ||
      (adapter_checked_ && extension->path() == verified_path_)) {
    return;
  }
  adapter_verifying_ = true;
  adapter_verified_ = false;
  verified_path_ = extension->path();
  const bool fixture = base::CommandLine::ForCurrentProcess()->HasSwitch(
      "shuttle-native-passkey-fixture");
  base::ThreadPool::PostTaskAndReplyWithResult(
      FROM_HERE, {base::MayBlock()},
      base::BindOnce(
          [](base::FilePath path, bool fixture, std::string version) {
            std::string source;
            if (!base::ReadFileToString(
                    path.AppendASCII("background/background.js"), &source)) {
              return false;
            }
            const auto digest =
                base::HexEncodeLower(crypto::hash::Sha256(source));
            return digest == (fixture ? "e324b979066f45b71f73f7ce1cbec23c6a7f0ed75dd5db02db4569d8f2aba83b"
                : version == "8.12.44.33"
                    ? "370e3179223a94e744bdce20355d2d76b52e083708fac490e126c361455b3b83"
                    : "4317acb43cc55051cd419d6dd4ede0a2c1dd9eae94a8cb28a4ee0431f7f2a6cd");
          },
          verified_path_, fixture, Version()),
      base::BindOnce(
          [](base::WeakPtr<NativePasskeyController> self, bool valid) {
            if (!self) {
              return;
            }
            self->adapter_verifying_ = false;
            self->adapter_verified_ = valid;
            self->adapter_checked_ = true;
          },
          weak_factory_.GetWeakPtr()));
}

void NativePasskeyController::Navigation(
    const std::string& target,
    content::NavigationHandle* navigation) {
  auto it = requests_.find(target);
  if (it == requests_.end()) {
    return;
  }
  auto* notification = it->second.notification.AsRenderFrameHostIfValid();
  if (navigation->IsInPrimaryMainFrame() ||
      (notification && navigation->GetFrameTreeNodeId() ==
                           notification->GetFrameTreeNodeId())) {
    it->second.cancelled = true;
    it->second.candidates.clear();
  }
}
void NativePasskeyController::GateCommand(int id, const std::string& method,
                                          base::DictValue params) {
  if (!gate_host_) {
    return;
  }
  const auto json = base::WriteJson(base::DictValue().Set("id", id)
      .Set("method", method).Set("params", std::move(params))).value();
  gate_host_->DispatchProtocolMessage(gate_client_.get(), base::as_byte_span(json));
}
void NativePasskeyController::ArmSigningGate() {
  if (invalid_ || gate_host_ || !PinnedAdapter()) {
    return;
  }
  const auto workers = extensions::ProcessManager::Get(profile_)->GetServiceWorkersForExtension(kExtension);
  if (workers.size() != 1 || !workers.front().start_token) {
    return;
  }
  gate_host_ = content::DevToolsAgentHost::GetForServiceWorker(
      extensions::util::GetServiceWorkerContextForExtensionId(kExtension, profile_), workers.front().version_id);
  if (!gate_host_ || gate_host_->GetBrowserContext() != profile_ ||
      gate_host_->GetType() != "service_worker" || gate_host_->GetURL() !=
          GURL("chrome-extension://aeblfdkhhhdcdjpifhhbdiojplfjncoa/background/background.js")) {
    gate_host_ = nullptr;
    return;
  }
  if (gate_host_->IsAttached()) {
    Invalidate();
    return;
  }
  worker_ = workers.front();
  const bool fixture = base::CommandLine::ForCurrentProcess()->HasSwitch("shuttle-native-passkey-fixture");
  if (fixture) {
    caller_line_ = 64; caller_column_ = 49; caller_end_column_ = 73;
    gate_line_ = 62; gate_column_ = 36; gate_end_column_ = 43;
  } else if (Version() == "8.12.44.33") {
    caller_line_ = 87; caller_column_ = 628894; caller_end_column_ = 628973;
    gate_line_ = 33; gate_column_ = 75841; gate_end_column_ = 75908;
  } else {
    caller_line_ = 87; caller_column_ = 614566; caller_end_column_ = 614645;
    gate_line_ = 34; gate_column_ = 76167; gate_end_column_ = 76232;
  }
  gate_client_ = std::make_unique<NativePasskeyGateClient>(weak_factory_.GetWeakPtr(), gate_host_);
  if (!gate_host_->AttachClient(gate_client_.get())) {
    Invalidate();
    return;
  }
  // Never inspect scopes, arguments, credentials, script source or WebAuthn.
  // Admission stays disabled until the pinned pre-call breakpoint resolves.
  GateCommand(1, "Debugger.enable", base::DictValue());
}
bool NativePasskeyController::AuthorizedCaller(const base::DictValue& params) const {
  auto has_caller = [this](const base::ListValue* frames, bool synchronous) {
    if (!frames) {
      return false;
    }
    for (const auto& value : *frames) {
      const auto* frame = value.GetIfDict();
      const auto* location = synchronous && frame ? frame->FindDict("location") : frame;
      if (location && Text(*location, "scriptId") == gate_script_ &&
          location->FindInt("lineNumber") == caller_line_ &&
          location->FindInt("columnNumber").value_or(-1) >= caller_column_ &&
          location->FindInt("columnNumber").value_or(-1) <= caller_end_column_) {
        return true;
      }
    }
    return false;
  };
  if (has_caller(params.FindList("callFrames"), true)) {
    return true;
  }
  const auto* trace = params.FindDict("asyncStackTrace");
  for (int depth = 0; trace && depth < 32; ++depth) {
    if (has_caller(trace->FindList("callFrames"), false)) {
      return true;
    }
    trace = trace->FindDict("parent");
  }
  return false;
}
bool NativePasskeyController::SigningAuthorized() {
  if (invalid_ || !gate_ready_ || gate_resumed_ || !WorkerAlive() || !PinnedAdapter()) {
    return false;
  }
  for (auto& [target, request] : requests_) {
    auto* tab = SessionManager::FindTab(target);
    auto* document = request.document.AsRenderFrameHostIfValid();
    auto* prompt = request.notification.AsRenderFrameHostIfValid();
    if (request.signing_pending && request.consumed && !request.cancelled &&
        request.supported && request.candidates.size() == 1 && document && prompt && tab &&
        !tab->IsLoading() && document == tab->GetPrimaryMainFrame() &&
        content::WebContents::FromRenderFrameHost(prompt) == tab &&
        service_->AgentOfTab(tab) == request.agent && SessionManager::SessionOf(tab) == request.session &&
        document->GetLastCommittedOrigin().Serialize() == request.origin &&
        base::TimeTicks::Now() <= request.expires &&
        base::TimeTicks::Now() <= request.signing_expires) {
      request.signing_pending = false;
      gate_resumed_ = true;
      return true;
    }
  }
  return false;
}
void NativePasskeyController::DispatchProtocolMessage(
    content::DevToolsAgentHost* host, base::span<const uint8_t> message) {
  if (host != gate_host_.get() || invalid_) {
    return;
  }
  const auto packet = base::JSONReader::ReadDict(
      std::string_view(reinterpret_cast<const char*>(message.data()), message.size()), base::JSON_PARSE_RFC);
  if (!packet) {
    Invalidate();
    return;
  }
  const auto id = packet->FindInt("id");
  if (packet->Find("error")) {
    Invalidate();
    return;
  }
  if (id == 1) {
    GateCommand(4, "Debugger.setAsyncCallStackDepth", base::DictValue().Set("maxDepth", 32));
    return;
  }
  if (id == 4) {
    GateCommand(2, "Debugger.setBreakpointByUrl", base::DictValue()
        .Set("url", gate_host_->GetURL().spec()).Set("lineNumber", gate_line_)
        .Set("columnNumber", gate_column_));
    return;
  }
  if (id == 2) {
    const auto* result = packet->FindDict("result");
    const auto* locations = result ? result->FindList("locations") : nullptr;
    const auto* location = locations && locations->size() == 1 ? locations->front().GetIfDict() : nullptr;
    if (locations && locations->empty() && result && !Text(*result, "breakpointId").empty()) {
      gate_breakpoint_ = Text(*result, "breakpointId");
      return;
    }
    if (!location || location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        Text(*location, "scriptId").empty() || Text(*result, "breakpointId").empty()) {
      Invalidate();
      return;
    }
    gate_script_ = Text(*location, "scriptId");
    gate_breakpoint_ = Text(*result, "breakpointId");
    gate_ready_ = true;
    return;
  }
  const auto method = Text(*packet, "method");
  if (method == "Debugger.breakpointResolved" && !gate_ready_) {
    const auto* params = packet->FindDict("params");
    const auto* location = params ? params->FindDict("location") : nullptr;
    if (!location || Text(*params, "breakpointId") != gate_breakpoint_ ||
        location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        Text(*location, "scriptId").empty()) {
      Invalidate();
      return;
    }
    gate_script_ = Text(*location, "scriptId");
    gate_ready_ = true;
  } else if (method == "Debugger.paused") {
    gate_paused_ = true;
    const auto* params = packet->FindDict("params");
    const auto* frames = params ? params->FindList("callFrames") : nullptr;
    const auto* hits = params ? params->FindList("hitBreakpoints") : nullptr;
    const auto* frame = frames && !frames->empty() ? frames->front().GetIfDict() : nullptr;
    const auto* location = frame ? frame->FindDict("location") : nullptr;
    if (!location || Text(*location, "scriptId") != gate_script_ ||
        location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        !hits || hits->size() != 1 || !hits->front().is_string() ||
        hits->front().GetString() != gate_breakpoint_ || !AuthorizedCaller(*params) || !SigningAuthorized()) {
      // Leave the worker paused. Detaching/resuming on refusal would sign.
      Invalidate();
      return;
    }
    GateCommand(3, "Debugger.resume", base::DictValue());
  } else if (method == "Debugger.resumed") {
    gate_paused_ = false;
    if (!gate_resumed_) {
      Invalidate();
    }
  } else if ((method == "Debugger.scriptParsed" && gate_ready_ &&
              packet->FindDict("params") &&
              Text(*packet->FindDict("params"), "url") == gate_host_->GetURL().spec() &&
              Text(*packet->FindDict("params"), "scriptId") != gate_script_) ||
             (method == "Debugger.breakpointResolved" && gate_ready_) ||
             method == "Debugger.globalObjectCleared" ||
             method == "Inspector.detached" || method == "Inspector.targetCrashed") {
    Invalidate();
  }
}
void NativePasskeyController::AgentHostClosed(content::DevToolsAgentHost* host) {
  Invalidate();
}

bool NativePasskeyController::WorkerAlive() const {
  if (!worker_ || !worker_->start_token) {
    return false;
  }
  const auto workers = extensions::ProcessManager::Get(profile_)->GetServiceWorkersForExtension(kExtension);
  return workers.size() == 1 && workers.front() == *worker_ &&
      workers.front().start_token == worker_->start_token;
}
void NativePasskeyController::Invalidate(int source_line) {
  if (!invalid_) {
    invalidation_site_ = source_line;
    VLOG(1) << "native passkey invalidated site=" << source_line;
  }
  invalid_ = true;
  gate_ready_ = false;
  for (auto& [target, request] : requests_) {
    request.cancelled = true;
    request.candidates.clear();
    request.permit = false;
    request.signing_pending = false;
    if (request.delivery_pending) {
      request.delivery_pending = false;
      Reply(Status("approval_delivery_unknown"));
    }
  }
}
void NativePasskeyController::Closed(const extensions::PortId& port) {
  channels_.erase(port.GetChannelId());
  for (auto& [target, request] : requests_) {
    // A USO configuration reply is one-shot. Its closure is expected.
    if (request.request_port.GetChannelId() == port.GetChannelId()) {
      request.cancelled = true;
      request.candidates.clear();
      request.permit = false;
    }
  }
}
bool NativePasskeyController::Observe(const extensions::ChannelEndpoint& source,
                                      const extensions::PortId& port,
                                      const extensions::Message& message) {
  auto it = channels_.find(port.GetChannelId());
  auto* actual = source.is_for_render_frame() ? source.GetRenderFrameHost() : nullptr;
  const bool background = Background(source);
  std::optional<extensions::WorkerId> source_worker;
  if (background) {
    size_t matching_workers = 0;
    for (const auto& live : extensions::ProcessManager::Get(profile_)->GetServiceWorkersForExtension(kExtension)) {
      if (live == source.GetWorkerId() && live.start_token) {
        source_worker = live;
        ++matching_workers;
      }
    }
    if (!source_worker || matching_workers != 1) {
      Invalidate();
      return false;
    }
  }
  if (message.format() != extensions::mojom::SerializationFormat::kJson ||
      message.data().size() > 16 * 1024 * 1024) {
    Invalidate();
    return false;
  }
  // Replies to pinned background presentation requests are not renderer
  // commands. Admit only the explicitly prepared or live request document.
  const bool setup_reply = !invalid_ && !port.is_opener && PinnedAdapter() &&
      message.data().size() <= 256 * 1024 &&
      ((!ceremony_started_ && armed_target_.empty() &&
        ((ExtensionFrame(actual) && !actual->GetParent() &&
          (actual->GetLastCommittedURL().path() == "/popup/index.html" ||
           actual->GetLastCommittedURL().path() == "/app/app.html")) ||
         AccountSetupScope(actual) || RegistrationScope(actual))) || PromptReplyScope(actual));
  auto envelope = base::JSONReader::ReadDict(message.data(), base::JSON_PARSE_RFC);
  if (!envelope) {
    if (setup_reply) {
      return true;
    }
    Invalidate();
    return false;
  }
  const auto operation = Text(*envelope, "name");
  if (((ExtensionFrame(actual) && !ceremony_started_ &&
      operation.size() <= 128 && operation.find_first_not_of(
          "abcdefghijklmnopqrstuvwxyz0123456789-") == std::string::npos) ||
       (AccountSetupScope(actual) && AccountSetupMessage(operation)))) {
    VLOG(1) << "native passkey setup operation=" << operation
            << " tracked=" << (it != channels_.end())
            << " opener=" << port.is_opener
            << " success=" << (Text(*envelope, "type") == "Success")
            << " pinned=" << PinnedAdapter();
  }
  if (it != channels_.end() && it->second.registration) {
    auto* frame = it->second.document.AsRenderFrameHostIfValid();
    if (!RegistrationScope(frame) || !registration_started_ || message.data().size() > 256 * 1024) return false;
    const auto type = Text(*envelope,"type");
    if (background && !port.is_opener) {
      if (type == "new-passkey-data") {
        const auto* data = envelope->FindDict("data");
        const auto* selected = data ? data->FindDict("defaultSuggestedVaultId") : nullptr;
        registration_default_vault_matches_ = selected &&
            Text(*selected,"accountUuid") == registration_account_ && Text(*selected,"vaultUuid") == registration_vault_;
      }
      return type == "new-passkey-data" || type == "update-passkey-data" ||
          type == "passkey-register-success" || type == "locked-preview-passkey-data" ||
          type == "b5x-unlocked" || type == "b5x-locked" || type == "error" || type == "pm-health-check-request";
    }
    if (actual != frame || !port.is_opener) return false;
    if (type == "new-passkey-save") {
      const auto* data = envelope->FindDict("data");
      const auto* destination = data ? data->FindDict("accountVaultUuid") : nullptr;
      if (registration_saved_ || envelope->size() != 2 || !data || data->size() != 1 ||
          !destination || destination->size() != 2 ||
          Text(*destination,"accountUuid") != registration_account_ || Text(*destination,"vaultUuid") != registration_vault_) return false;
      registration_saved_ = true;
      return true;
    }
    return type == "passkey-unlocked" || type == "passkey-locked" || type == "pm-health-check-response";
  }
  if (ceremony_started_ && (Text(*envelope, "type") == "b5x-locked" ||
      Text(*envelope, "type") == "native-lock-state" ||
      Text(*envelope, "type") == "passkey-locked")) {
    Invalidate();
  }
  const auto type = Text(*envelope, "type");
  if (background && ceremony_started_ &&
      (operation == "items-updated" || operation == "accounts-and-vaults-changed" ||
       operation == "lock-state-changed")) {
    Invalidate();
  }
  // The gate binds the browser-owned worker identity before admission.
  // A different running worker permanently invalidates this run.
  if (background && worker_ && (*source_worker != *worker_ || source_worker->start_token != worker_->start_token)) {
    Invalidate();
    return false;
  }
  if (type == "select-passkey-item") {
    return false;
  }
  if (setup_reply) {
    return true;
  }
  if (it == channels_.end()) {
    // Stock UI replies to background-initiated configuration queries use the
    // responder end of an untracked channel, not a new renderer command.
    if (!ceremony_started_ && !invalid_ && !port.is_opener &&
        PinnedAdapter() && ExtensionFrame(actual) && !actual->GetParent() &&
        (actual->GetLastCommittedURL().path() == "/popup/index.html" ||
         actual->GetLastCommittedURL().path() == "/app/app.html") &&
        message.data().size() <= 256 * 1024 &&
        (type == "Success" || type == "Error" || type == "NoListener")) {
      return true;
    }
    // Native-host messages and worker-to-content UI updates do not carry
    // renderer commands. Their stock code is part of the pinned adapter.
    return background || source.is_for_native_host();
  }
  auto& channel = it->second;
  auto* frame = channel.document.AsRenderFrameHostIfValid();
  auto* tab = frame ? content::WebContents::FromRenderFrameHost(frame) : nullptr;
  if (!tab) {
    return false;
  }
  const auto target = SessionManager::TargetIdOf(tab);
  auto request_it = requests_.find(target);
  if (!port.is_opener) {
    if (!background || !PinnedAdapter()) {
      return false;
    }
    const std::string pending = std::exchange(channel.pending, {});
    if (channel.inventory_ui && SetupMessage(pending) &&
        (invalid_ || ceremony_started_ || !armed_target_.empty())) {
      return false;
    }
    if (channel.account_setup) {
      if (!AccountSetupScope(frame) || !AccountSetupMessage(pending)) {
        return false;
      }
      VLOG(1) << "native account setup reply operation=" << pending
              << " success=" << (type == "Success")
              << " error=" << (type == "Error");
    }
    if (pending == "get-item-list-entries") {
      return channel.inventory_ui && envelope->size() == 2 &&
          type == "Success" && envelope->FindList("data");
    }
    if (message.data().size() > 256 * 1024) {
      Invalidate();
      return false;
    }
    if (pending == "create-credential") {
      const auto* data = envelope->FindDict("data");
      registration_completed_ = registration_saved_ && type == "Success" && data &&
          Text(*data,"type") == "create-credential-success";
    }
    if (pending != "uso-configuration") {
      return true;
    }
    if (request_it == requests_.end()) {
      return false;
    }
    auto& request = request_it->second;
    if (channel.generation != request.candidate_generation) {
      return false;
    }
    request.candidates.clear();
    request.action.clear();
    request.permit = false;
    request.notification = frame->GetWeakDocumentPtr();
    const auto* result = envelope->FindDict("data");
    const auto* data = result ? result->FindDict("data") : nullptr;
    const auto* state = data ? data->FindDict("state") : nullptr;
    const auto* entries = state ? state->FindList("data") : nullptr;
    const bool valid = channel.uso && !invalid_ && gate_ready_ && WorkerAlive() &&
        request.supported && !request.cancelled && !request.consumed &&
        type == "Success" && result && result->FindBool("ok").value_or(false) &&
        state && Text(*state, "type") == "entry-list" &&
        !state->Find("fillSessionState") && entries && entries->size() <= 32;
    if (!valid) {
      request.prompt_state = type != "Success" ? "configuration_error"
          : !result || !result->FindBool("ok").value_or(false) ? "configuration_not_ok"
          : !state || Text(*state, "type") != "entry-list" ? "entry_list_unavailable"
          : state->Find("fillSessionState") ? "continuation_state"
          : !entries || entries->size() > 32 ? "entry_list_invalid"
          : "request_ineligible";
      request.supported = false;
      return true;
    }
    for (const auto& entry : *entries) {
      const auto* e = entry.GetIfDict();
      const auto* d = e ? e->FindDict("data") : nullptr;
      const auto* item = d ? d->FindDict("item") : nullptr;
      if (!e || !d) {
        request.prompt_state = "entry_invalid";
        request.supported = false;
        break;
      }
      if (Text(*e, "type") != "passkey") {
        if (Text(*e, "type") != "autofill" && Text(*e, "type") != "sign-in-with" &&
            Text(*e, "type") != "catalog-app") {
          request.prompt_state = "entry_type_unsupported";
          request.supported = false;
          break;
        }
        continue;
      }
      const auto title = d ? Text(*d, "title") : std::string();
      const auto username = d ? Text(*d, "subtitle") : std::string();
      if (!item || title.empty() || title.size() > 1024 ||
          username.empty() || username.size() > 1024 ||
          Text(*d, "mediation") != "required") {
        request.prompt_state = "passkey_entry_invalid";
        request.supported = false;
        break;
      }
      auto candidate = base::DictValue().Set("title", title).Set("username", username);
      for (const auto& [input, output] :
           {std::pair{"accountUuid", "account_id"}, {"vaultUuid", "vault_id"}, {"itemUuid", "item_id"}}) {
        const auto value = Text(*item, input);
        if (value.empty() || value.size() > 128) {
          request.prompt_state = "item_identity_incomplete";
          request.supported = false;
        }
        candidate.Set(output, value);
      }
      request.candidates.Append(std::move(candidate));
      // Reuse the entire authenticated entry as the stock action payload.
      request.action = e->Clone();
    }
    if (request.supported) {
      request.prompt_state = request.candidates.empty() ? "no_passkey_entries" : "ready";
    }
    return true;
  }
  if (actual != frame || message.data().size() > 256 * 1024) {
    Invalidate();
    return false;
  }
  if (channel.account_setup && AccountSetupScope(frame) && !invalid_ &&
      PinnedAdapter() && AccountSetupMessage(operation)) {
    channel.pending = operation;
    return true;
  }
  if (operation == "uso-click-entry") {
    if (request_it == requests_.end()) {
      return false;
    }
    auto& request = request_it->second;
    auto inspect_args = base::DictValue().Set("operation", "inspect")
        .Set("agent", request.agent).Set("session", request.session).Set("target", target);
    const auto metadata = Inspect(inspect_args);
    const auto* action = envelope->FindDict("data");
    if (Text(metadata, "status") != "ok" || !channel.uso ||
        frame != request.notification.AsRenderFrameHostIfValid() ||
        !request.permit || !request.delivery_pending ||
        base::TimeTicks::Now() > request.permit_expires ||
        !action || *action != request.action || envelope->size() != 2) {
      return false;
    }
    // Consume at the actual renderer message boundary, before dispatch.
    request.permit = false;
    request.consumed = true;
    request.signing_pending = true;
    request.signing_expires = base::TimeTicks::Now() + base::Seconds(10);
    request.delivery_pending = false;
    Reply(Status("approved").Set("inspect_only", false));
    return true;
  }
  if (operation == "get-item-list-entries" && channel.inventory_ui &&
      !ceremony_started_) {
    channel.pending = operation;
    return true;
  }
  if (operation == "uso-configuration" && channel.uso &&
      request_it != requests_.end() &&
      !request_it->second.cancelled) {
    const auto* data = envelope->FindDict("data");
    if (envelope->size() != 2 || !data || data->size() != 1 ||
        !data->FindBool("isFirstRender").has_value()) {
      Invalidate();
      return false;
    }
    if (request_it->second.consumed) {
      if (frame != request_it->second.notification.AsRenderFrameHostIfValid()) {
        return false;
      }
      // Stock refreshes its pending UI after selection. This reply is display
      // only: it can never refresh eligibility or extend the signing lease.
      channel.pending = "uso-presentation";
      return true;
    }
    // Bind freshness when the query is sent, never when its reply arrives.
    channel.generation = ++request_it->second.candidate_generation;
    request_it->second.handle = base::UnguessableToken::Create().ToString();
    request_it->second.action.clear();
    request_it->second.candidates.clear();
    request_it->second.permit = false;
    request_it->second.prompt_state = "configuration_pending";
    channel.pending = operation;
    return true;
  }
  if (operation == "create-credential") {
    const auto* data = envelope->FindDict("data");
    const auto* key = data ? data->FindDict("publicKey") : nullptr;
    const auto* rp = key ? key->FindDict("rp") : nullptr;
    const auto* user = key ? key->FindDict("user") : nullptr;
    if (!RegistrationScope(frame) || frame != registration_document_.AsRenderFrameHostIfValid() ||
        registration_started_ || !rp || Text(*rp,"id") != frame->GetLastCommittedOrigin().host() ||
        !user || !base::StartsWith(Text(*user,"name"),"vaultwire-disposable-")) return false;
    registration_started_ = true;
    channel.pending = operation;
    return true;
  }
  if (RegistrationScope(frame) && ExtensionFrame(frame) &&
      (operation == "hydrate-notifications" || operation == "get-settings-configuration" ||
       operation == "get-default-account-info" || operation == "get-review-prompt-status" ||
       operation == "can-request-unlock" || operation == "is-account-locked" ||
       operation == "record-view-event" || operation == "record-view-event-all-accounts" ||
       operation == "record-click-event" || operation == "record-click-event-first-account" ||
       operation == "record-click-event-all-accounts" || operation == "resize-notification" ||
       operation == "set-page-inert" || operation == "focus-notification" ||
       operation == "delete-notification" || operation == "set-fullscreen-notification")) {
    channel.pending = operation;
    return true;
  }
  if (operation == "get-credential") {
    // Setup pages may make their own authentication requests. Only the exact
    // document explicitly armed over the private broker can begin this trial.
    if (armed_target_.empty() || target != armed_target_ ||
        frame != armed_document_.AsRenderFrameHostIfValid() ||
        service_->AgentOfTab(tab) != armed_agent_ ||
        SessionManager::SessionOf(tab) != armed_session_ ||
        frame->GetLastCommittedOrigin().Serialize() != armed_origin_) {
      preparation_request_blocked_ = true;
      return false;
    }
    if (frame != tab->GetPrimaryMainFrame() || ExtensionFrame(frame) ||
        service_->AgentOfTab(tab).empty() || SessionManager::SessionOf(tab).empty() ||
        !PinnedAdapter() || !gate_ready_ || invalid_ || !WorkerAlive()) {
      return false;
    }
    if (ceremony_started_) {
      Invalidate();
      return false;
    }
    const auto* data = envelope->FindDict("data");
    const auto* key = data ? data->FindDict("publicKey") : nullptr;
    Request request;
    request.document = frame->GetWeakDocumentPtr();
    request.request_port = port;
    request.agent = service_->AgentOfTab(tab);
    request.session = SessionManager::SessionOf(tab);
    request.origin = frame->GetLastCommittedOrigin().Serialize();
    request.rp_id = key ? Text(*key, "rpId") : std::string();
    if (request.rp_id.empty()) {
      request.rp_id = frame->GetLastCommittedOrigin().host();
    }
    request.handle = base::UnguessableToken::Create().ToString();
    request.expires = base::TimeTicks::Now() + base::Seconds(60);
    const auto* allow = key ? key->Find("allowCredentials") : nullptr;
    const bool unfiltered = !allow || (allow->is_list() && allow->GetList().empty());
    request.supported = key && unfiltered && Text(*data, "mediation") == "required" &&
        frame->GetLastCommittedOrigin().scheme() == "https" &&
        request.rp_id == frame->GetLastCommittedOrigin().host();
    if (!request.supported) {
      return false;
    }
    ceremony_started_ = true;
    ProtectionLatch() = true;
    for (const auto& host : content::DevToolsAgentHost::GetOrCreateAll()) {
      if (host != gate_host_) {
        host->ForceDetachAllSessions();
      }
    }
    request.observer = std::make_unique<CeremonyObserver>(tab,
        base::BindRepeating(&NativePasskeyController::Navigation,
                           weak_factory_.GetWeakPtr(), target));
    const bool supported = request.supported;
    requests_.insert_or_assign(target, std::move(request));
    return supported;
  }
  // Only the pinned extension's top-level UI may initialize and unlock before
  // the request. Setup messages cannot cross the signing boundary or run later.
  if (channel.inventory_ui && !ceremony_started_ && armed_target_.empty() && !invalid_ &&
      PinnedAdapter() && SetupMessage(operation)) {
    channel.pending = operation;
    return true;
  }
  // Allow only inspected presentation and read operations. In particular no
  // settings mutation, alternate autofill, sign-in-with or legacy selection
  // can establish a continuation or sign outside the one-use permit.
  if (operation == "lock" || operation == "lock-account" ||
      operation == "uso-dismiss" || operation == "uso-destroy-frame") {
    Invalidate();
    return operation == "lock" || operation == "lock-account";
  }
  return operation == "get-app-configuration" ||
      operation == "get-frame-manager-configuration" ||
      operation == "get-nested-frame-configuration" ||
      operation == "frame-manager-heartbeat" ||
      operation == "get-extension-locked" ||
      operation == "should-intercept-webauthn-request" ||
      operation == "uso-resize" || operation == "remove-notification-frame";
}
base::DictValue NativePasskeyController::Toolbar(const base::DictValue& arguments) {
  const auto action = Text(arguments, "action");
  if (arguments.size() != 5 || Text(arguments, "operation") != "toolbar" ||
      (action != "open-menu" && action != "click-onepassword" && action != "status" &&
       action != "focus-popup" && action != "test-password-input") ||
      invalid_ || ceremony_started_ || Protected() || !armed_target_.empty() ||
      setup_session_.empty() || !PinnedAdapter()) {
    return Status("not_ready");
  }
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!tab || tab->GetBrowserContext() != profile_ ||
      service_->AgentOfTab(tab) != setup_agent_ ||
      Text(arguments, "agent") != setup_agent_ ||
      SessionManager::SessionOf(tab) != setup_session_ ||
      Text(arguments, "session") != setup_session_) {
    return Status("ownership_mismatch");
  }
  // The private operator explicitly chose this prepared trial. Public session
  // focus remains conservative when another session is visible.
  if (action == "open-menu" && !SessionManager::ShowTab(tab)) return Status("inactive_target");
  BrowserWindowInterface* browser = nullptr;
  for (auto* candidate : GetAllBrowserWindowInterfaces()) {
    if (candidate->GetProfile() == profile_ && candidate->GetTabStripModel() &&
        candidate->GetTabStripModel()->GetActiveWebContents() == tab) {
      browser = candidate;
      break;
    }
  }
  if (!browser) {
    return Status("inactive_target");
  }
  auto* view = BrowserView::GetBrowserViewForBrowser(browser);
  auto* toolbar = view ? view->toolbar() : nullptr;
  auto* desktop = toolbar ? toolbar->extensions_container_for_testing() : nullptr;
  auto* button = toolbar ? toolbar->GetExtensionsButton() : nullptr;
  if (!desktop || !button) {
    return Status("unsupported_toolbar");
  }
  if (action == "open-menu") {
    if (!button->IsDrawn() || !button->GetEnabled()) {
      return Status("menu_button_unavailable");
    }
    if (!desktop->IsExtensionsMenuShowing()) {
      button->button_controller()->NotifyClick();
    }
    toolbar_menu_document_ = tab->GetPrimaryMainFrame()->GetWeakDocumentPtr();
  } else if (action == "click-onepassword") {
    if (!desktop->IsExtensionsMenuShowing() ||
        toolbar_menu_document_.AsRenderFrameHostIfValid() != tab->GetPrimaryMainFrame()) {
      return Status("menu_not_open");
    }
    views::Button* entry_button = nullptr;
    auto* coordinator = desktop->GetExtensionsMenuCoordinatorForTesting();
    if (coordinator && coordinator->IsShowing()) {
      auto* delegate = coordinator->GetDelegateForTesting();
      auto* page = delegate ? delegate->GetMainPageViewForTesting() : nullptr;
      if (page) {
        for (auto* entry : page->GetMenuEntries()) {
          if (entry->extension_id() == kExtension) {
            entry_button = entry->action_button_for_testing();
          }
        }
      }
    } else if (auto* menu = ExtensionsMenuView::GetExtensionsMenuViewForTesting()) {
      for (const auto& entry : menu->extensions_menu_items_for_testing()) {
        if (entry->view_model()->GetId() == kExtension) {
          entry_button = entry->primary_action_button_for_testing();
        }
      }
    }
    if (!entry_button || !entry_button->IsDrawn() || !entry_button->GetEnabled()) {
      return Status("extension_button_unavailable");
    }
    // Dispatch the real menu button callback. Never create a replacement tab,
    // force openPopup, inspect credentials or interact inside the popup.
    entry_button->button_controller()->NotifyClick();
    toolbar_menu_document_ = content::WeakDocumentPtr();
  } else if (action == "focus-popup" || action == "test-password-input") {
    auto* popup = OwnPopup(profile_);
    if (!popup || !popup->GetWidget()->IsVisible() || !popup->host()->has_loaded_once()) {
      return Status("popup_unavailable");
    }
    auto* frame = popup->host()->host_contents()->GetPrimaryMainFrame();
    if (action == "focus-popup") {
      auto widget = popup->GetWidget()->GetWeakPtr();
      auto document = frame->GetWeakDocumentPtr();
      popup->GetWidget()->Activate();
      popup = OwnPopup(profile_);
      if (!widget || !popup || popup->GetWidget() != widget.get() ||
          document.AsRenderFrameHostIfValid() != popup->host()->host_contents()->GetPrimaryMainFrame()) {
        popup_focus_state_ = "closed_on_activation";
        return Status("popup_closed_during_focus");
      }
      widget->GetFocusManager()->SetFocusedView(popup->GetInitiallyFocusedView());
      popup = OwnPopup(profile_);
      if (!widget || !popup || popup->GetWidget() != widget.get()) {
        popup_focus_state_ = "closed_on_view_focus";
        return Status("popup_closed_during_focus");
      }
      popup->host()->host_contents()->Focus();
      frame = document.AsRenderFrameHostIfValid();
      if (!frame || !widget || !widget->IsVisible()) {
        popup_focus_state_ = "closed_on_contents_focus";
        return Status("popup_closed_during_focus");
      }
      popup_focus_state_ = "pending";
      // Fixed DOM predicates only. Never return field values or accept script
      // from the operator transport. Refuse any existing password input.
      frame->ExecuteJavaScriptInIsolatedWorld(
          u"(()=>{const f=[...document.querySelectorAll('input[type=password]')].filter(e=>e.getClientRects().length);if(f.length!==1)return 'field_unavailable';const e=f[0];if(e.disabled||e.readOnly)return 'field_disabled';if(e.value.length!==0)return 'field_not_empty';e.focus();if(!document.hasFocus())return 'document_not_focused';return document.activeElement===e?'focused_empty':'focus_failed';})()",
          base::BindOnce([](base::WeakPtr<NativePasskeyController> self, base::Value value) {
            if (!self) return;
            const auto* state = value.GetIfString();
            self->popup_focus_state_ = state &&
                (*state == "field_unavailable" || *state == "field_disabled" ||
                 *state == "field_not_empty" || *state == "focused_empty" || *state == "focus_failed" || *state == "document_not_focused")
                ? *state : "focus_failed";
          }, weak_factory_.GetWeakPtr()), ISOLATED_WORLD_ID_CHROME_INTERNAL);
    } else {
      if (popup_input_used_) return Status("input_test_already_used");
      auto* client = PasswordClient(popup);
      if (popup_focus_state_ != "focused_empty" || !client) return Status("password_input_not_ready");
      popup_input_used_ = true;
      popup_input_state_ = "inserting_dummy";
      auto document = frame->GetWeakDocumentPtr();
      client->InsertText(u"shuttle-input-check-not-a-password",
          ui::TextInputClient::InsertTextCursorBehavior::kMoveCursorAfterText);
      frame = document.AsRenderFrameHostIfValid();
      if (!frame) {
        popup_input_state_ = "refused_without_submit";
        return Status("popup_closed_during_input");
      }
      frame->ExecuteJavaScriptInIsolatedWorld(
          u"(()=>{const e=document.activeElement;return e?.type==='password'&&e.value==='shuttle-input-check-not-a-password';})()",
          base::BindOnce([](base::WeakPtr<NativePasskeyController> self,
                            content::WeakDocumentPtr document, base::Value value) {
            if (!self) return;
            auto* current = OwnPopup(self->profile_);
            if (!value.is_bool() || !value.GetBool() || !current ||
                document.AsRenderFrameHostIfValid() != current->host()->host_contents()->GetPrimaryMainFrame() ||
                self->invalid_ || self->ceremony_started_ || !self->armed_target_.empty() ||
                !PasswordClient(current)) {
              self->popup_input_state_ = "refused_without_submit";
              return;
            }
            // Exactly one Enter, and only after verifying the fixed dummy
            // string. No existing or unknown field value can be submitted.
            self->popup_input_state_ = "dummy_verified_enter_dispatched";
            auto live_document = current->host()->host_contents()->GetPrimaryMainFrame()->GetWeakDocumentPtr();
            auto* target = current->host()->host_contents()->GetRenderWidgetHostView()->GetRenderWidgetHost();
            ui::KeyEvent down(ui::EventType::kKeyPressed, ui::VKEY_RETURN, ui::EF_NONE);
            input::NativeWebKeyboardEvent key_down(down);
            key_down.skip_if_unhandled = true;
            target->ForwardKeyboardEvent(key_down);
            if (live_document.AsRenderFrameHostIfValid()) {
              ui::KeyEvent up(ui::EventType::kKeyReleased, ui::VKEY_RETURN, ui::EF_NONE);
              input::NativeWebKeyboardEvent key_up(up);
              key_up.skip_if_unhandled = true;
              target->ForwardKeyboardEvent(key_up);
            }
          }, weak_factory_.GetWeakPtr(), frame->GetWeakDocumentPtr()),
          ISOLATED_WORLD_ID_CHROME_INTERNAL);
    }
  }
  auto result = Status("toolbar_checked")
      .Set("menu_visible", desktop->IsExtensionsMenuShowing())
      .Set("menu_button_visible", button->IsDrawn())
      .Set("menu_button_enabled", button->GetEnabled())
      .Set("action_runner_present", extensions::ExtensionActionRunner::GetForWebContents(tab) != nullptr);
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)->enabled_extensions().GetByID(kExtension);
  const auto* extension_action = extension ? extensions::ExtensionActionManager::Get(profile_)->GetExtensionAction(*extension) : nullptr;
  const int tab_id = sessions::SessionTabHelper::IdForTab(tab).id();
  result.Set("action_has_popup", extension_action && extension_action->HasPopup(tab_id));
  auto* popup = ExtensionPopup::last_popup_for_testing();
  const bool own_popup = popup && popup->host() &&
      popup->host()->extension_id() == kExtension &&
      popup->host()->host_contents()->GetBrowserContext() == profile_;
  result.Set("popup_created", own_popup);
  result.Set("popup_loaded", own_popup && popup->host()->has_loaded_once());
  result.Set("popup_visible", own_popup && popup->GetWidget() && popup->GetWidget()->IsVisible());
  result.Set("popup_active", own_popup && popup->GetWidget() && popup->GetWidget()->IsActive());
  auto* content_view = own_popup ? popup->host()->host_contents()->GetRenderWidgetHostView() : nullptr;
  result.Set("popup_content_focused", content_view && content_view->HasFocus());
  auto* focused_view = own_popup && popup->GetWidget()->GetFocusManager()
      ? popup->GetWidget()->GetFocusManager()->GetFocusedView() : nullptr;
  result.Set("popup_view_focused", focused_view && popup->GetInitiallyFocusedView()->Contains(focused_view));
  result.Set("password_input_focused", own_popup && PasswordClient(popup));
  result.Set("popup_focus_state", popup_focus_state_);
  result.Set("popup_input_state", popup_input_state_);
  return result;
}
base::DictValue NativePasskeyController::Prepare(const base::DictValue& arguments) {
  if (arguments.size() != 4 || Text(arguments, "operation") != "prepare" ||
      invalid_ || ceremony_started_ || !armed_target_.empty() ||
      !setup_session_.empty()) {
    return Status("not_ready");
  }
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!tab || Text(arguments, "agent").empty() ||
      service_->AgentOfTab(tab) != Text(arguments, "agent") ||
      Text(arguments, "session").empty() ||
      SessionManager::SessionOf(tab) != Text(arguments, "session")) {
    return Status("ownership_mismatch");
  }
  setup_agent_ = Text(arguments, "agent");
  setup_session_ = Text(arguments, "session");
  return Status("preparing");
}
base::DictValue NativePasskeyController::Arm(const base::DictValue& arguments) {
  if (arguments.size() != 5 || Text(arguments, "operation") != "arm" ||
      invalid_ || !gate_ready_ || !WorkerAlive() || !PinnedAdapter() ||
      ceremony_started_ || !armed_target_.empty() || setup_session_.empty()) {
    return Status("not_ready");
  }
  if (registration_started_ && !registration_completed_) return Status("registration_incomplete");
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!tab || Text(arguments, "agent").empty() ||
      service_->AgentOfTab(tab) != Text(arguments, "agent") ||
      Text(arguments, "session").empty() ||
      SessionManager::SessionOf(tab) != Text(arguments, "session") ||
      Text(arguments, "agent") != setup_agent_ ||
      Text(arguments, "session") != setup_session_) {
    return Status("ownership_mismatch");
  }
  auto* frame = tab->GetPrimaryMainFrame();
  if (!frame || tab->IsLoading() || ExtensionFrame(frame) ||
      frame->GetLastCommittedOrigin().scheme() != "https" ||
      frame->GetLastCommittedOrigin().Serialize() != Text(arguments, "origin")) {
    return Status("origin_mismatch");
  }
  armed_document_ = frame->GetWeakDocumentPtr();
  armed_agent_ = Text(arguments, "agent");
  armed_session_ = Text(arguments, "session");
  armed_target_ = Text(arguments, "target");
  armed_origin_ = Text(arguments, "origin");
  setup_tabs_.clear();
  recovery_tab_.reset();
  registration_document_ = content::WeakDocumentPtr();
  registration_prompt_ = content::WeakDocumentPtr();
  return Status("armed");
}
base::DictValue NativePasskeyController::Inspect(const base::DictValue& arguments) {
  if (Text(arguments, "operation") != "inspect") {
    return Status("unsupported_operation");
  }
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!tab || service_->AgentOfTab(tab) != Text(arguments, "agent") ||
      Text(arguments, "agent").empty() ||
      SessionManager::SessionOf(tab) != Text(arguments, "session") ||
      Text(arguments, "session").empty()) {
    return Status("ownership_mismatch");
  }
  if (!PinnedAdapter() || !gate_ready_ || invalid_ || !WorkerAlive()) {
    return Status("stock_signing_gate_unavailable");
  }
  auto it = requests_.find(Text(arguments, "target"));
  if (it == requests_.end()) {
    return Status("unsupported_prompt");
  }
  auto& request = it->second;
  auto* document = request.document.AsRenderFrameHostIfValid();
  auto* prompt = request.notification.AsRenderFrameHostIfValid();
  if (request.consumed || !document || document != tab->GetPrimaryMainFrame() ||
      tab->IsLoading() || request.agent != Text(arguments, "agent") ||
      request.session != Text(arguments, "session") ||
      document->GetLastCommittedOrigin().Serialize() != request.origin ||
      base::TimeTicks::Now() > request.expires) {
    return Status("stale_request");
  }
  if (request.cancelled || !request.supported || !prompt ||
      !ExtensionFrame(prompt) || content::WebContents::FromRenderFrameHost(prompt) != tab ||
      request.candidates.empty()) {
    return Status("unsupported_prompt");
  }
  return Status("ok").Set("candidate_count", static_cast<int>(request.candidates.size()))
      .Set("candidates", request.candidates.Clone()).Set("origin", request.origin)
      .Set("rp_id", request.rp_id).Set("extension_version", Version())
      .Set("request_handle", request.handle).Set("identity_proven", true)
      .Set("candidate_total_known", true).Set("signing_gated", true)
      .Set("agent", request.agent).Set("session", request.session)
      .Set("target", Text(arguments, "target"));
}
base::DictValue NativePasskeyController::Approve(const base::DictValue& arguments) {
  auto inspect_args = arguments.Clone();
  inspect_args.Set("operation", "inspect");
  auto metadata = Inspect(inspect_args);
  if (Text(metadata, "status") != "ok") {
    return metadata;
  }
  auto& request = requests_.at(Text(arguments, "target"));
  const auto* identity = arguments.FindDict("candidate");
  if (request.delivery_pending || Text(arguments, "request_handle").empty() ||
      Text(arguments, "request_handle") != request.handle ||
      request.candidates.size() != 1 || !identity ||
      *identity != request.candidates.front().GetDict()) {
    return Status("refused");
  }
  auto* frame = request.notification.AsRenderFrameHostIfValid();
  request.permit = true;
  request.delivery_pending = true;
  request.permit_expires = base::TimeTicks::Now() + base::Seconds(2);
  // Fixed browser-owned invocation in the real extension document. There is
  // no caller-supplied JS and no caption/coordinate match. The real Mojo
  // message must still consume the permit in Observe before it is forwarded.
  const auto action = base::WriteJson(base::DictValue()
      .Set("name", "uso-click-entry").Set("data", request.action.Clone())).value();
  content::DevToolsAgentHost::GetOrCreateAll();
  action_host_ = content::DevToolsAgentHost::GetForId(frame->GetDevToolsFrameToken().ToString());
  if (!action_host_) {
    request.permit = false;
    request.delivery_pending = false;
    return Status("prompt_target_unavailable");
  }
  if (action_host_->GetBrowserContext() != profile_ ||
      action_host_->GetURL() != frame->GetLastCommittedURL() ||
      action_host_->GetType() != "iframe") {
    request.permit = false;
    request.delivery_pending = false;
    return Status("prompt_target_identity_mismatch");
  }
  action_client_ = std::make_unique<NativePasskeyGateClient>(weak_factory_.GetWeakPtr(), action_host_);
  if (!action_host_->AttachClient(action_client_.get())) {
    request.permit = false;
    request.delivery_pending = false;
    return Status("prompt_debugger_busy");
  }
  const auto command = base::WriteJson(base::DictValue().Set("id", 1)
      .Set("method", "Runtime.evaluate").Set("params", base::DictValue()
          .Set("expression", "void chrome.runtime.sendMessage(" + action + ").catch(()=>{});")
          .Set("returnByValue", false).Set("awaitPromise", false))).value();
  action_host_->DispatchProtocolMessage(action_client_.get(), base::as_byte_span(command));
  return Status("delivery_pending");
}
void NativePasskeyController::Reply(base::DictValue result) {
  if (!socket_.is_valid()) {
    return;
  }
  const auto response = base::WriteJson(result).value_or("{}");
  if (send(socket_.get(), response.data(), response.size(), MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
    timer_.Stop();
    socket_.reset();
    Invalidate();
  }
}
content::RenderFrameHost* NativePasskeyController::VerificationFrame(
    const base::DictValue& arguments) const {
  if (arguments.size() != 4 || Text(arguments, "operation") != "verify" ||
      !gate_resumed_ || Text(arguments, "target") != armed_target_) return nullptr;
  const auto it = requests_.find(armed_target_);
  auto* tab = SessionManager::FindTab(armed_target_);
  if (it == requests_.end() || !it->second.consumed || !tab ||
      tab->GetBrowserContext() != profile_ || tab->IsLoading() ||
      Text(arguments, "agent") != armed_agent_ || Text(arguments, "session") != armed_session_ ||
      service_->AgentOfTab(tab) != armed_agent_ || SessionManager::SessionOf(tab) != armed_session_) return nullptr;
  auto* frame = it->second.document.AsRenderFrameHostIfValid();
  const bool fixture = base::CommandLine::ForCurrentProcess()->HasSwitch("shuttle-native-passkey-fixture");
  if (!frame || frame != tab->GetPrimaryMainFrame() ||
      frame != armed_document_.AsRenderFrameHostIfValid() ||
      frame->GetLastCommittedOrigin().Serialize() != armed_origin_ ||
      armed_origin_ != (fixture ? "https://www.webauthn.me" : "https://webauthn.io")) return nullptr;
  return frame;
}
base::DictValue NativePasskeyController::Verify(const base::DictValue& arguments) {
  auto* frame = VerificationFrame(arguments);
  if (!frame) return Status("verification_unavailable");
  verification_pending_ = true;
  const auto generation = ++verification_generation_;
  verification_expires_ = base::TimeTicks::Now() + base::Seconds(5);
  frame->ExecuteJavaScriptInIsolatedWorld(
      u"document.documentElement.dataset.nativeTrial === 'verified'",
      base::BindOnce([](base::WeakPtr<NativePasskeyController> self,
                        base::DictValue arguments, uint64_t generation, base::Value value) {
        if (!self || !self->verification_pending_ || generation != self->verification_generation_) return;
        self->verification_pending_ = false;
        const bool verified = self->VerificationFrame(arguments) && value.is_bool() && value.GetBool();
        self->Reply(Status(verified ? "verified" : "verification_incomplete")
            .Set("test_server_verified", verified)
            .Set("signing_permit_consumed", self->gate_resumed_));
      }, weak_factory_.GetWeakPtr(), arguments.Clone(), generation),
      ISOLATED_WORLD_ID_CHROME_INTERNAL);
  return Status("verification_pending");
}
base::DictValue NativePasskeyController::Diagnostics() const {
  auto result = Status(gate_ready_ && WorkerAlive() && !invalid_ ? "ready" : "not_ready")
      .Set("invalidation_site", invalidation_site_)
      .Set("signing_permit_consumed", gate_resumed_)
      .Set("request_armed", !armed_target_.empty())
      .Set("preparation_bound", !setup_session_.empty())
      .Set("ceremony_started", ceremony_started_)
      .Set("preparation_request_blocked", preparation_request_blocked_);
  const auto it = requests_.find(armed_target_);
  result.Set("request_present", it != requests_.end());
  if (it != requests_.end()) {
    const auto& request = it->second;
    result.Set("prompt_state", request.prompt_state);
    result.Set("prompt_bound", request.notification.AsRenderFrameHostIfValid() != nullptr);
    result.Set("request_supported", request.supported);
    result.Set("request_cancelled", request.cancelled);
    result.Set("request_expired", base::TimeTicks::Now() > request.expires);
    result.Set("candidate_count", static_cast<int>(request.candidates.size()));
  }
  return result;
}
void NativePasskeyController::Poll() {
  if (verification_pending_) {
    if (base::TimeTicks::Now() > verification_expires_) {
      verification_pending_ = false;
      ++verification_generation_;
      Reply(Status("verification_timeout"));
    }
    return;
  }
  VerifyAdapter();
  ArmSigningGate();
  if (gate_ready_ && !WorkerAlive()) {
    Invalidate();
  }
  bool delivery_pending = false;
  for (auto& [target, request] : requests_) {
    if (request.delivery_pending && base::TimeTicks::Now() > request.permit_expires) {
      request.delivery_pending = false;
      request.permit = false;
      request.cancelled = true;
      Reply(Status("approval_delivery_unknown"));
    }
    delivery_pending |= request.delivery_pending;
  }
  if (delivery_pending || !socket_.is_valid()) {
    return;
  }
  std::array<char, 8192> bytes;
  const ssize_t count = recv(socket_.get(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC);
  if (count < 0) {
    return;
  }
  if (!count) {
    timer_.Stop();
    socket_.reset();
    Invalidate();
    return;
  }
  auto args = count < static_cast<ssize_t>(bytes.size())
      ? base::JSONReader::ReadDict(std::string_view(bytes.data(), count), base::JSON_PARSE_RFC)
      : std::nullopt;
  auto result = !args ? Status("invalid_request")
      : Text(*args, "operation") == "arm" ? Arm(*args)
      : Text(*args, "operation") == "prepare" ? Prepare(*args)
      : Text(*args, "operation") == "toolbar" ? Toolbar(*args)
      : Text(*args, "operation") == "account" ? Account(*args)
      : Text(*args, "operation") == "verify" ? Verify(*args)
      : Text(*args, "operation") == "registration" ? Registration(*args)
      : Text(*args, "operation") == "approve" ? Approve(*args)
      : Text(*args, "operation") == "cancel" ? Status("cancelled")
      : Text(*args, "operation") == "status" ? Diagnostics()
      : Inspect(*args);
  if (args && Text(*args, "operation") == "cancel") {
    Invalidate();
  }
  if (Text(result, "status") != "delivery_pending" &&
      Text(result, "status") != "verification_pending") {
    Reply(std::move(result));
  }
}
}  // namespace shuttle
