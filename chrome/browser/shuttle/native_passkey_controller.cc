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
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "crypto/hash.h"
#include "extensions/browser/api/messaging/channel_endpoint.h"
#include "extensions/browser/api/messaging/message_service.h"
#include "extensions/browser/extension_registry.h"
#include "extensions/browser/extension_util.h"
#include "extensions/common/api/messaging/message.h"
#include "extensions/common/api/messaging/messaging_endpoint.h"
#include "extensions/common/extension.h"
#include "url/origin.h"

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
      channel_type != extensions::mojom::ChannelType::kSendMessage) {
    return;
  }
  auto* frame = source.GetRenderFrameHost();
  auto* tab = frame ? content::WebContents::FromRenderFrameHost(frame) : nullptr;
  if (!tab) {
    return;
  }
  const bool inventory_ui = frame == tab->GetPrimaryMainFrame() &&
      ExtensionFrame(frame) &&
      (frame->GetLastCommittedURL().path() == "/popup/index.html" ||
       frame->GetLastCommittedURL().path() == "/app/app.html");
  const bool uso = ExtensionFrame(frame) && frame->GetParent() &&
      frame->GetLastCommittedURL().path() ==
          "/inline/universal-sign-on/universal-sign-on.html";
  if ((!inventory_ui && service_->AgentOfTab(tab).empty()) ||
      (!inventory_ui && !uso && frame != tab->GetPrimaryMainFrame())) {
    return;
  }
  if (channels_.size() >= 256) {
    Invalidate();
    return;
  }
  Channel channel;
  channel.document = frame->GetWeakDocumentPtr();
  channel.inventory_ui = inventory_ui;
  channel.uso = uso;
  channels_.insert_or_assign(port.GetChannelId(), std::move(channel));
}
bool NativePasskeyController::Enabled() {
  return !Instances().empty();
}
bool NativePasskeyController::Protected() {
  return ProtectionLatch();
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
void NativePasskeyController::Invalidate() {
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
  auto envelope = base::JSONReader::ReadDict(message.data(), base::JSON_PARSE_RFC);
  if (!envelope) {
    Invalidate();
    return false;
  }
  const auto operation = Text(*envelope, "name");
  if (Text(*envelope, "type") == "b5x-locked" ||
      Text(*envelope, "type") == "native-lock-state" ||
      Text(*envelope, "type") == "passkey-locked") {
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
  if (it == channels_.end()) {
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
    if (pending == "get-item-list-entries") {
      return channel.inventory_ui && envelope->size() == 2 &&
          type == "Success" && envelope->FindList("data");
    }
    if (message.data().size() > 256 * 1024) {
      Invalidate();
      return false;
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
      request.supported = false;
      return true;
    }
    for (const auto& entry : *entries) {
      const auto* e = entry.GetIfDict();
      const auto* d = e ? e->FindDict("data") : nullptr;
      const auto* item = d ? d->FindDict("item") : nullptr;
      if (!e || !d) {
        request.supported = false;
        break;
      }
      if (Text(*e, "type") != "passkey") {
        if (Text(*e, "type") != "autofill" && Text(*e, "type") != "sign-in-with" &&
            Text(*e, "type") != "catalog-app") {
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
        request.supported = false;
        break;
      }
      auto candidate = base::DictValue().Set("title", title).Set("username", username);
      for (const auto& [input, output] :
           {std::pair{"accountUuid", "account_id"}, {"vaultUuid", "vault_id"}, {"itemUuid", "item_id"}}) {
        const auto value = Text(*item, input);
        if (value.empty() || value.size() > 128) {
          request.supported = false;
        }
        candidate.Set(output, value);
      }
      request.candidates.Append(std::move(candidate));
      // Reuse the entire authenticated entry as the stock action payload.
      request.action = e->Clone();
    }
    return true;
  }
  if (actual != frame || message.data().size() > 256 * 1024) {
    Invalidate();
    return false;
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
    channel.pending = operation;
    return true;
  }
  if (operation == "get-credential") {
    if (frame != tab->GetPrimaryMainFrame() || ExtensionFrame(frame) ||
        service_->AgentOfTab(tab).empty() || SessionManager::SessionOf(tab).empty() ||
        !PinnedAdapter() || !gate_ready_ || invalid_ || !WorkerAlive()) {
      return false;
    }
    if (ceremony_started_) {
      Invalidate();
      return false;
    }
    ceremony_started_ = true;
    ProtectionLatch() = true;
    for (const auto& host : content::DevToolsAgentHost::GetOrCreateAll()) {
      if (host != gate_host_) {
        host->ForceDetachAllSessions();
      }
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
    request.observer = std::make_unique<CeremonyObserver>(tab,
        base::BindRepeating(&NativePasskeyController::Navigation,
                           weak_factory_.GetWeakPtr(), target));
    const bool supported = request.supported;
    requests_.insert_or_assign(target, std::move(request));
    return supported;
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
void NativePasskeyController::Poll() {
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
      : Text(*args, "operation") == "approve" ? Approve(*args)
      : Text(*args, "operation") == "cancel" ? Status("cancelled")
      : Text(*args, "operation") == "status" ? Status(gate_ready_ && WorkerAlive() && !invalid_ ? "ready" : "not_ready")
          .Set("signing_permit_consumed", gate_resumed_)
      : Inspect(*args);
  if (args && Text(*args, "operation") == "cancel") {
    Invalidate();
  }
  if (Text(result, "status") != "delivery_pending") {
    Reply(std::move(result));
  }
}
}  // namespace shuttle
