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
#include "extensions/common/api/messaging/message.h"
#include "extensions/common/api/messaging/messaging_endpoint.h"
#include "extensions/common/extension.h"
#include "url/origin.h"

namespace shuttle {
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
  if (source.is_for_service_worker()) {
    return source.GetWorkerId().extension_id == kExtension;
  }
  auto* frame =
      source.is_for_render_frame() ? source.GetRenderFrameHost() : nullptr;
  return ExtensionFrame(frame) && !frame->GetParent();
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
      !source.is_for_render_frame()) {
    return;
  }
  auto* frame = source.GetRenderFrameHost();
  if (!frame) {
    return;
  }
  auto* tab = content::WebContents::FromRenderFrameHost(frame);
  if (!tab) {
    return;
  }
  const bool inventory_ui =
      frame == tab->GetPrimaryMainFrame() && ExtensionFrame(frame) &&
      (frame->GetLastCommittedURL().path() == "/popup/index.html" ||
       frame->GetLastCommittedURL().path() == "/app/app.html") &&
      channel_type == extensions::mojom::ChannelType::kSendMessage;
  if (service_->AgentOfTab(tab).empty() && !inventory_ui) {
    return;
  }
  // A page's DOM or a claimed URL/port name cannot qualify as this frame.
  const bool notification = ExtensionFrame(frame) &&
                            frame->GetLastCommittedURL().path() ==
                                "/inline/notification/notification.html" &&
                            base::StartsWith(name, "passkey-signin-prompt/");
  if (!notification && frame != tab->GetPrimaryMainFrame()) {
    return;
  }
  // Bound retained state even if the extension churns ports.
  if (channels_.size() >= 256 && !channels_.contains(port.GetChannelId())) {
    // Never evict channels that still observe a native candidate generation.
    return;
  }
  channels_.insert_or_assign(
      port.GetChannelId(),
      Channel{frame->GetWeakDocumentPtr(), notification, inventory_ui});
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
  return adapter_verified_ && extension && Version() == kVersion &&
         extension->path() == verified_path_;
}
void NativePasskeyController::VerifyAdapter() {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  if (!extension || Version() != kVersion || adapter_verifying_ ||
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
          [](base::FilePath path, bool fixture) {
            std::string source;
            if (!base::ReadFileToString(
                    path.AppendASCII("background/background.js"), &source)) {
              return false;
            }
            const auto digest =
                base::HexEncodeLower(crypto::hash::Sha256(source));
            return digest == (fixture ? "fc95a3eeb02cf1ad0031d6fc9d7c1f6d6dd091"
                                        "3ffdb980b0bd30a4843db421fb"
                                      : "4317acb43cc55051cd419d6dd4ede0a2c1dd9e"
                                        "ae94a8cb28a4ee0431f7f2a6cd");
          },
          verified_path_, fixture),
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
void NativePasskeyController::Closed(const extensions::PortId& port) {
  channels_.erase(port.GetChannelId());
  for (auto& [target, request] : requests_) {
    if (request.prompt_port.GetChannelId() == port.GetChannelId() ||
        request.request_port.GetChannelId() == port.GetChannelId()) {
      request.supported = false;
      request.candidates.clear();
    }
  }
}
bool NativePasskeyController::Observe(const extensions::ChannelEndpoint& source,
                                      const extensions::PortId& port,
                                      const extensions::Message& message) {
  auto it = channels_.find(port.GetChannelId());
  auto* source_frame =
      source.is_for_render_frame() ? source.GetRenderFrameHost() : nullptr;
  auto* source_tab =
      source_frame ? content::WebContents::FromRenderFrameHost(source_frame)
                   : nullptr;
  const bool protected_source =
      it != channels_.end() || Background(source) ||
      ExtensionFrame(source_frame) ||
      (source_tab && !service_->AgentOfTab(source_tab).empty());
  // The popup receives its full inventory in a single reply. Only that
  // authenticated UI request may exceed the prompt bound; never a page,
  // notification, selection, or unrelated extension response.
  const bool inventory_response =
      it != channels_.end() && it->second.inventory_ui &&
      it->second.inventory_pending && !port.is_opener && Background(source);
  const bool inventory_reply =
      inventory_response && it->second.document.AsRenderFrameHostIfValid() &&
      PinnedAdapter() && base::TimeTicks::Now() <= it->second.inventory_expires;
  if (inventory_response) {
    // A small result or error consumes the same one-shot response allowance.
    it->second.inventory_pending = false;
  }
  const size_t message_limit = inventory_reply ? 16 * 1024 * 1024 : 256 * 1024;
  if (message.format() != extensions::mojom::SerializationFormat::kJson ||
      message.data().size() > message_limit) {
    return !protected_source;
  }
  auto envelope =
      base::JSONReader::ReadDict(message.data(), base::JSON_PARSE_RFC);
  if (!envelope) {
    return !protected_source;
  }
  if (Text(*envelope, "type") == "select-passkey-item") {
    return false;
  }
  if (message.data().size() > 256 * 1024) {
    if (!inventory_reply || envelope->size() != 2 ||
        Text(*envelope, "type") != "Success" || !envelope->FindList("data")) {
      return false;
    }
    return true;
  }
  const auto operation = Text(*envelope, "name");
  if (protected_source && operation != "get-credential" &&
      operation != "should-intercept-webauthn-request" &&
      (operation.find("credential") != std::string::npos ||
       operation.find("passkey") != std::string::npos)) {
    return false;
  }
  if (it != channels_.end() && it->second.inventory_ui && port.is_opener &&
      source_frame == it->second.document.AsRenderFrameHostIfValid()) {
    it->second.inventory_pending = operation == "get-item-list-entries";
    it->second.inventory_expires = base::TimeTicks::Now() + base::Seconds(30);
  }
  if (operation == "get-credential" &&
      (it == channels_.end() || it->second.notification || !port.is_opener)) {
    return false;
  }
  if (it == channels_.end()) {
    return true;
  }
  auto* frame = it->second.document.AsRenderFrameHostIfValid();
  if (!frame) {
    channels_.erase(it);
    return operation != "get-credential";
  }
  auto* tab = content::WebContents::FromRenderFrameHost(frame);
  if (!tab || service_->AgentOfTab(tab).empty()) {
    return true;
  }
  // Read only a bounded JSON envelope. No raw message or credential material
  // is retained, logged, serialized to the caller or written to disk.
  if (message.data().size() > 256 * 1024) {
    return true;
  }
  auto parsed =
      base::JSONReader::ReadDict(message.data(), base::JSON_PARSE_RFC);
  if (!parsed) {
    return true;
  }
  const std::string target = SessionManager::TargetIdOf(tab);
  auto* actual_frame =
      source.is_for_render_frame() ? source.GetRenderFrameHost() : nullptr;
  if (operation == "get-credential" &&
      (actual_frame != frame || frame != tab->GetPrimaryMainFrame())) {
    return false;
  }
  if (!it->second.notification && port.is_opener && actual_frame == frame &&
      Text(*parsed, "name") == "get-credential") {
    const auto* data = parsed->FindDict("data");
    const auto* key = data ? data->FindDict("publicKey") : nullptr;
    auto previous = requests_.find(target);
    if (previous != requests_.end() &&
        previous->second.document.AsRenderFrameHostIfValid()) {
      previous->second.ambiguous = true;
      previous->second.supported = false;
      previous->second.candidates.clear();
      return false;
    }
    Request request;
    request.request_port = port;
    request.observer = std::make_unique<CeremonyObserver>(
        tab, base::BindRepeating(&NativePasskeyController::Navigation,
                                 weak_factory_.GetWeakPtr(), target));
    // One ceremony per prototype process. All lane connections remain denied
    // until process exit, including outstanding object handles and responses.
    ProtectionLatch() = true;
    base::SingleThreadTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE,
        base::BindOnce(&content::DevToolsAgentHost::DetachAllClients));
    request.document = frame->GetWeakDocumentPtr();
    request.agent = service_->AgentOfTab(tab);
    request.session = SessionManager::SessionOf(tab);
    request.origin = frame->GetLastCommittedOrigin().Serialize();
    request.rp_id = key ? Text(*key, "rpId") : std::string();
    if (request.rp_id.empty()) {
      request.rp_id = frame->GetLastCommittedOrigin().host();
    }
    request.supported =
        key &&
        (!data->Find("mediation") || Text(*data, "mediation") == "optional" ||
         Text(*data, "mediation") == "required") &&
        frame->GetLastCommittedOrigin().scheme() == "https" &&
        request.rp_id == frame->GetLastCommittedOrigin().host();
    request.handle = base::UnguessableToken::Create().ToString();
    request.expires = base::TimeTicks::Now() + base::Seconds(30);
    if (requests_.size() >= 64) {
      requests_.clear();
    }
    // Stock Universal Sign On may sign inside this handler before emitting
    // any prompt. A selection-only permit cannot protect that route. Keep
    // real-extension requests blocked until a signing boundary is available.
    const bool fixture = base::CommandLine::ForCurrentProcess()->HasSwitch(
        "shuttle-native-passkey-fixture");
    request.stock_gate_unavailable = !fixture;
    const bool supported = request.supported && PinnedAdapter() && fixture;
    requests_.insert_or_assign(target, std::move(request));
    if (!supported) {
      return false;
    }
  }
  auto request_it = requests_.find(target);
  if (request_it == requests_.end()) {
    return true;
  }
  auto& request = request_it->second;
  if (!it->second.notification) {
    return true;
  }
  const auto type = Text(*parsed, "type");
  if ((port.is_opener && actual_frame == frame) ||
      (!port.is_opener && Background(source))) {
    if (type == "error" || type == "sign-in-success" ||
        type == "use-system-passkeys" || type == "timeout") {
      request.supported = false;
      request.candidates.clear();
    }
    if (type == "b5x-locked" ||
        (type == "native-lock-state" && parsed->FindDict("data") &&
         parsed->FindDict("data")->FindBool("locked").value_or(true))) {
      request.locked = true;
      request.cancelled = true;
      request.candidates.clear();
    }
  }
  if (port.is_opener && actual_frame == frame &&
      Text(*parsed, "type") == "passkey-locked") {
    request.locked = true;
    request.cancelled = true;
    request.candidates.clear();
  }
  if (!port.is_opener && Background(source) &&
      Text(*parsed, "type") == "sign-in-with-passkey") {
    request.candidates.clear();
    request.handle = base::UnguessableToken::Create().ToString();
    request.notification = frame->GetWeakDocumentPtr();
    request.prompt_port = port.GetOppositePortId();
    const auto* data = parsed->FindDict("data");
    const auto* options = data ? data->FindList("options") : nullptr;
    request.supported = request.supported && options && options->size() <= 32 &&
                        data->FindInt("candidate_total").value_or(-1) ==
                            static_cast<int>(options->size());
    if (options && options->size() <= 32) {
      for (const auto& option : *options) {
        const auto* o = option.GetIfDict();
        const auto* title = o ? o->FindString("title") : nullptr;
        const auto* username = o ? o->FindString("username") : nullptr;
        auto local_id = o ? o->FindInt("localId") : std::nullopt;
        if (!title || title->empty() || title->size() > 1024 || !username ||
            username->empty() || username->size() > 1024 || !local_id) {
          request.supported = false;
          request.candidates.clear();
          break;
        }
        auto candidate = base::DictValue()
                             .Set("title", *title)
                             .Set("username", *username)
                             .Set("local_id", *local_id);
        for (const auto field : {"account_id", "vault_id", "item_id"}) {
          const auto value = Text(*o, field);
          if (!value.empty() && value.size() <= 128) {
            candidate.Set(field, value);
          }
        }
        request.candidates.Append(std::move(candidate));
      }
    }
  }
  return true;
}
base::DictValue NativePasskeyController::Inspect(
    const base::DictValue& arguments) {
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
  auto it = requests_.find(Text(arguments, "target"));
  if (it == requests_.end()) {
    return Status("unsupported_prompt");
  }
  auto& request = it->second;
  auto* document = request.document.AsRenderFrameHostIfValid();
  if (request.consumed || !document || document != tab->GetPrimaryMainFrame() ||
      tab->IsLoading() || request.agent != Text(arguments, "agent") ||
      request.session != Text(arguments, "session") ||
      document->GetLastCommittedOrigin().Serialize() != request.origin ||
      base::TimeTicks::Now() > request.expires) {
    return Status("stale_request");
  }
  if (Version() != kVersion) {
    return Status("unsupported_prompt");
  }
  if (request.locked) {
    return Status("JC_UNLOCK_NEEDED");
  }
  if (request.stock_gate_unavailable) {
    return Status("stock_signing_gate_unavailable")
        .Set("origin", request.origin)
        .Set("rp_id", request.rp_id)
        .Set("extension_version", Version())
        .Set("agent", request.agent)
        .Set("session", request.session)
        .Set("target", Text(arguments, "target"));
  }
  if (request.cancelled || request.ambiguous || !request.supported ||
      !request.notification.AsRenderFrameHostIfValid() ||
      request.candidates.empty()) {
    return Status("unsupported_prompt");
  }
  base::ListValue candidates;
  for (const auto& c : request.candidates) {
    auto candidate = c.GetDict().Clone();
    candidate.Remove("local_id");
    candidates.Append(std::move(candidate));
  }
  return Status("ok")
      .Set("candidate_count", static_cast<int>(candidates.size()))
      .Set("candidates", std::move(candidates))
      .Set("origin", request.origin)
      .Set("rp_id", request.rp_id)
      .Set("extension_version", Version())
      .Set("request_handle", request.handle)
      .Set("identity_proven", false)
      .Set("candidate_total_known", true)
      .Set("signing_gated", true)
      .Set("agent", request.agent)
      .Set("session", request.session)
      .Set("target", Text(arguments, "target"));
}
base::DictValue NativePasskeyController::Approve(
    const base::DictValue& arguments) {
  if (!base::CommandLine::ForCurrentProcess()->HasSwitch(
          "shuttle-native-passkey-fixture")) {
    return Status("stock_signing_gate_unavailable");
  }
  auto inspect_args = arguments.Clone();
  inspect_args.Set("operation", "inspect");
  auto metadata = Inspect(inspect_args);
  if (Text(metadata, "status") != "ok") {
    return metadata;
  }
  auto& request = requests_.at(Text(arguments, "target"));
  if (!PinnedAdapter() || Text(arguments, "request_handle").empty() ||
      Text(arguments, "request_handle") != request.handle ||
      request.candidates.size() != 1) {
    return Status("refused");
  }
  // Consume before delivery, on the same UI task as document/owner/generation
  // validation. No renderer event or coordinate click can retarget this port.
  request.consumed = true;
  const auto local_id =
      request.candidates.front().GetDict().FindInt("local_id");
  if (!local_id) {
    return Status("unsupported_prompt");
  }
  auto* messaging = extensions::MessageService::Get(profile_);
  if (!messaging->HasNativePasskeyChannel(request.prompt_port)) {
    return Status("stale_request");
  }
  auto selection = base::WriteJson(base::DictValue()
                                       .Set("type", "select-passkey-item")
                                       .Set("data", base::DictValue().Set(
                                                        "localId", *local_id)))
                       .value();
  messaging->PostMessage(request.prompt_port,
                         extensions::Message(selection, false, true));
  return Status("approved").Set("inspect_only", false);
}
void NativePasskeyController::Poll() {
  VerifyAdapter();
  std::array<char, 8192> bytes;
  const ssize_t count =
      recv(socket_.get(), bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_TRUNC);
  if (count < 0) {
    return;
  }
  if (!count) {
    timer_.Stop();
    socket_.reset();
    return;
  }
  auto args =
      count < static_cast<ssize_t>(bytes.size())
          ? base::JSONReader::ReadDict(std::string_view(bytes.data(), count),
                                       base::JSON_PARSE_RFC)
          : std::nullopt;
  auto result = !args ? Status("invalid_request")
                : Text(*args, "operation") == "approve" ? Approve(*args)
                : Text(*args, "operation") == "cancel"  ? Status("cancelled")
                                                        : Inspect(*args);
  if (args && Text(*args, "operation") == "cancel") {
    auto it = requests_.find(Text(*args, "target"));
    if (it != requests_.end()) {
      it->second.cancelled = true;
      it->second.candidates.clear();
    }
  }
  const auto response = base::WriteJson(result).value_or("{}");
  if (send(socket_.get(), response.data(), response.size(),
           MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
    timer_.Stop();
    socket_.reset();
  }
}
}  // namespace shuttle
