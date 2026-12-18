// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license in LICENSE.
#include "chrome/browser/shuttle/native_passkey_controller.h"

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#include "base/command_line.h"
#include "base/files/file_util.h"
#include "base/functional/bind.h"
#include "base/json/json_reader.h"
#include "base/json/json_writer.h"
#include "base/logging.h"
#include "base/no_destructor.h"
#include "base/strings/string_number_conversions.h"
#include "base/strings/string_util.h"
#include "base/strings/utf_string_conversions.h"
#include "base/task/sequenced_task_runner.h"
#include "base/task/thread_pool.h"
#include "base/unguessable_token.h"
#include "chrome/browser/profiles/profile.h"
#include "chrome/browser/shuttle/session_manager.h"
#include "chrome/browser/shuttle/shuttle_service.h"
#include "chrome/common/chrome_isolated_world_ids.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/navigation_handle.h"
#include "content/public/browser/render_frame_host.h"
#include "content/public/browser/service_worker_context.h"
#include "content/public/browser/web_contents.h"
#include "content/public/browser/web_contents_observer.h"
#include "crypto/hash.h"
#include "extensions/browser/api/messaging/channel_endpoint.h"
#include "extensions/browser/extension_registry.h"
#include "extensions/browser/extension_util.h"
#include "extensions/browser/process_manager.h"
#include "extensions/common/api/messaging/message.h"
#include "extensions/common/api/messaging/messaging_endpoint.h"
#include "extensions/common/extension.h"
#include "third_party/blink/public/common/storage_key/storage_key.h"
#include "url/origin.h"

namespace shuttle {

// Browser-owned DevTools client. Never detached while the worker may be
// paused at the gate: detaching resumes the paused call.
class NativePasskeyGateClient final : public content::DevToolsAgentHostClient {
 public:
  explicit NativePasskeyGateClient(
      base::WeakPtr<NativePasskeyController> controller)
      : controller_(std::move(controller)) {}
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
};

class CeremonyObserver : public content::WebContentsObserver {
 public:
  CeremonyObserver(
      content::WebContents* tab,
      base::RepeatingCallback<void(content::NavigationHandle*)> navigation,
      base::RepeatingClosure gone)
      : content::WebContentsObserver(tab),
        navigation_(std::move(navigation)),
        gone_(std::move(gone)) {}
  void DidStartNavigation(content::NavigationHandle* navigation) override {
    navigation_.Run(navigation);
  }
  void WebContentsDestroyed() override { gone_.Run(); }

 private:
  base::RepeatingCallback<void(content::NavigationHandle*)> navigation_;
  base::RepeatingClosure gone_;
};

namespace {

constexpr char kExtension[] = "aeblfdkhhhdcdjpifhhbdiojplfjncoa";
constexpr base::TimeDelta kArmLifetime = base::Seconds(90);
constexpr base::TimeDelta kRequestLifetime = base::Seconds(60);
constexpr base::TimeDelta kPermitLifetime = base::Seconds(2);
constexpr base::TimeDelta kSigningLease = base::Seconds(10);
constexpr base::TimeDelta kGateStartLimit = base::Seconds(15);
constexpr base::TimeDelta kGateReleaseLimit = base::Seconds(3);
constexpr base::TimeDelta kWorkerStopLimit = base::Seconds(10);
constexpr size_t kMaxRendererMessage = 256 * 1024;

using Controllers =
    std::map<content::BrowserContext*, NativePasskeyController*>;
Controllers& Instances() {
  static base::NoDestructor<Controllers> controllers;
  return *controllers;
}
std::string Text(const base::DictValue& value, std::string_view key) {
  const auto* s = value.FindString(key);
  return s ? *s : std::string();
}
bool Fixture() {
  return base::CommandLine::ForCurrentProcess()->HasSwitch(
      "shuttle-native-passkey-fixture");
}
bool ExtensionFrame(content::RenderFrameHost* frame) {
  return frame &&
         frame->GetLastCommittedOrigin().scheme() == "chrome-extension" &&
         frame->GetLastCommittedOrigin().host() == kExtension;
}
bool UsoFrame(content::RenderFrameHost* frame) {
  return ExtensionFrame(frame) && frame->GetParent() &&
         frame->GetLastCommittedURL().path() ==
             "/inline/universal-sign-on/universal-sign-on.html";
}
bool NotificationFrame(content::RenderFrameHost* frame) {
  return ExtensionFrame(frame) && frame->GetParent() &&
         frame->GetLastCommittedURL().path() ==
             "/inline/notification/notification.html";
}
bool Background(const extensions::ChannelEndpoint& source) {
  return source.is_for_service_worker() &&
         source.GetWorkerId().extension_id == kExtension;
}
base::DictValue MakeStatus(std::string_view status) {
  return base::DictValue().Set("status", status);
}
// Passkey operations a protected agent tab may only use inside its ceremony.
bool PasskeyOperation(std::string_view name, std::string_view type) {
  return name == "get-credential" || name == "create-credential" ||
         name == "select-passkey-item" || type == "select-passkey-item" ||
         type == "new-passkey-save" || type == "update-passkey-save";
}
// Presentation and read operations the stock prompt needs in the ceremony
// tab while a login request is live (the trial's inspected allowlist).
bool LoginPresentation(std::string_view name) {
  return name == "get-app-configuration" ||
         name == "get-frame-manager-configuration" ||
         name == "get-nested-frame-configuration" ||
         name == "frame-manager-heartbeat" ||
         name == "get-extension-locked" ||
         name == "should-intercept-webauthn-request" || name == "uso-resize" ||
         name == "remove-notification-frame";
}
// Save-prompt UI operations seen in the stock registration flow.
bool RegistrationPresentation(std::string_view name) {
  return name == "hydrate-notifications" ||
         name == "get-settings-configuration" ||
         name == "get-default-account-info" ||
         name == "get-review-prompt-status" || name == "can-request-unlock" ||
         name == "is-account-locked" || name == "record-view-event" ||
         name == "record-view-event-all-accounts" ||
         name == "record-click-event" ||
         name == "record-click-event-first-account" ||
         name == "record-click-event-all-accounts" ||
         name == "resize-notification" || name == "set-page-inert" ||
         name == "focus-notification" || name == "delete-notification" ||
         name == "set-fullscreen-notification" ||
         name == "get-app-configuration" ||
         name == "get-frame-manager-configuration" ||
         name == "get-nested-frame-configuration" ||
         name == "frame-manager-heartbeat" || name == "get-extension-locked";
}
bool SupportedMediation(std::string_view mediation) {
  return mediation.empty() || mediation == "required" ||
         mediation == "optional";
}
}  // namespace

NativePasskeyController::Ceremony::Ceremony() = default;
NativePasskeyController::Ceremony::~Ceremony() = default;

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
      getpeername(fd, reinterpret_cast<sockaddr*>(&address),
                  &address_length) ||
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
  // Profile teardown: never detach a client that may hold a paused call.
  static base::NoDestructor<
      std::vector<std::unique_ptr<NativePasskeyGateClient>>>
      retained;
  if (gate_client_) {
    retained->push_back(std::move(gate_client_));
  }
  for (auto& client : retired_) {
    retained->push_back(std::move(client));
  }
  if (action_client_ && action_host_) {
    action_host_->DetachClient(action_client_.get());
  }
  Instances().erase(profile_);
}

NativePasskeyController* NativePasskeyController::ForContext(
    content::BrowserContext* context) {
  auto it = Instances().find(context);
  return it == Instances().end() ? nullptr : it->second;
}

bool NativePasskeyController::Enabled() {
  return !Instances().empty();
}

bool NativePasskeyController::CeremonyTab(content::WebContents* contents) {
  if (!contents) {
    return false;
  }
  for (const auto& [context, controller] : Instances()) {
    const auto* ceremony = controller->ceremony_.get();
    if (ceremony && !ceremony->target.empty() &&
        (ceremony->requested || ceremony->registration_started) &&
        SessionManager::FindTab(ceremony->target) == contents) {
      return true;
    }
  }
  return false;
}

std::string NativePasskeyController::CeremonyTarget() {
  for (const auto& [context, controller] : Instances()) {
    const auto* ceremony = controller->ceremony_.get();
    if (ceremony && (ceremony->requested || ceremony->registration_started)) {
      return ceremony->target;
    }
  }
  return std::string();
}

std::string NativePasskeyController::Version() const {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  return extension ? extension->version().GetString() : std::string();
}

bool NativePasskeyController::PinnedAdapter() const {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  return adapter_verified_ && extension &&
         (Version() == "8.12.46.29" || Version() == "8.12.44.33") &&
         extension->path() == verified_path_;
}

void NativePasskeyController::VerifyAdapter() {
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  if (!extension ||
      (Version() != "8.12.46.29" && Version() != "8.12.44.33") ||
      adapter_verifying_ ||
      (adapter_checked_ && extension->path() == verified_path_)) {
    return;
  }
  adapter_verifying_ = true;
  adapter_verified_ = false;
  verified_path_ = extension->path();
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
            return digest ==
                   (fixture ? "e324b979066f45b71f73f7ce1cbec23c6a7f0ed75dd5db0"
                              "2db4569d8f2aba83b"
                    : version == "8.12.44.33"
                        ? "370e3179223a94e744bdce20355d2d76b52e083708fac490e"
                          "126c361455b3b83"
                        : "4317acb43cc55051cd419d6dd4ede0a2c1dd9eae94a8cb28a"
                          "4ee0431f7f2a6cd");
          },
          verified_path_, Fixture(), Version()),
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

// ---------------------------------------------------------------- scope

bool NativePasskeyController::OwnsTab(content::WebContents* tab,
                                      const std::string& agent,
                                      const std::string& session) const {
  return tab && tab->GetBrowserContext() == profile_ && !agent.empty() &&
         !session.empty() && service_->AgentOfTab(tab) == agent &&
         SessionManager::SessionOf(tab) == session;
}

bool NativePasskeyController::ProtectedTab(content::WebContents* tab) const {
  if (!tab || tab->GetBrowserContext() != profile_) {
    return false;
  }
  const auto agent = service_->AgentOfTab(tab);
  return !agent.empty() && protected_agents_.contains(agent);
}

bool NativePasskeyController::InCeremonyTab(
    content::RenderFrameHost* frame) const {
  if (!ceremony_ || !frame) {
    return false;
  }
  auto* tab = content::WebContents::FromRenderFrameHost(frame);
  return tab && tab == SessionManager::FindTab(ceremony_->target);
}

bool NativePasskeyController::LoginPromptScope(
    content::RenderFrameHost* frame) const {
  if (!ceremony_ || ceremony_->kind != "login" || !ceremony_->requested ||
      ceremony_->cancelled || ceremony_->consumed || !frame ||
      !PinnedAdapter() || !WorkerAlive() ||
      base::TimeTicks::Now() > ceremony_->expires) {
    return false;
  }
  auto* tab = SessionManager::FindTab(ceremony_->target);
  auto* document = ceremony_->armed_document.AsRenderFrameHostIfValid();
  return tab && document && document == tab->GetPrimaryMainFrame() &&
         content::WebContents::FromRenderFrameHost(frame) == tab &&
         OwnsTab(tab, ceremony_->agent, ceremony_->session) &&
         document->GetLastCommittedOrigin().Serialize() == ceremony_->origin &&
         (frame == document || UsoFrame(frame));
}

bool NativePasskeyController::RegistrationScope(
    content::RenderFrameHost* frame) const {
  if (!ceremony_ || ceremony_->kind != "register" || ceremony_->cancelled ||
      !frame || !PinnedAdapter() ||
      base::TimeTicks::Now() > ceremony_->expires) {
    return false;
  }
  auto* tab = SessionManager::FindTab(ceremony_->target);
  auto* document = ceremony_->armed_document.AsRenderFrameHostIfValid();
  return tab && document && document == tab->GetPrimaryMainFrame() &&
         content::WebContents::FromRenderFrameHost(frame) == tab &&
         OwnsTab(tab, ceremony_->agent, ceremony_->session) &&
         document->GetLastCommittedOrigin().Serialize() == ceremony_->origin &&
         (frame == document || NotificationFrame(frame));
}

void NativePasskeyController::Invalidate(int source_line) {
  if (!ceremony_) {
    return;
  }
  if (!ceremony_->cancelled) {
    ceremony_->invalidation_site = source_line;
    VLOG(1) << "native passkey ceremony invalidated site=" << source_line;
  }
  ceremony_->cancelled = true;
  ceremony_->stage = "cancelled";
  ceremony_->candidates.clear();
  ceremony_->permit = false;
  ceremony_->signing_pending = false;
  if (ceremony_->delivery_pending) {
    ceremony_->delivery_pending = false;
    Reply(MakeStatus("approval_delivery_unknown"));
  }
}

void NativePasskeyController::Navigation(
    content::NavigationHandle* navigation) {
  if (!ceremony_) {
    return;
  }
  auto* notification = ceremony_->notification.AsRenderFrameHostIfValid();
  auto* prompt = ceremony_->save_prompt.AsRenderFrameHostIfValid();
  if (navigation->IsInPrimaryMainFrame() ||
      (notification &&
       navigation->GetFrameTreeNodeId() == notification->GetFrameTreeNodeId()) ||
      (prompt &&
       navigation->GetFrameTreeNodeId() == prompt->GetFrameTreeNodeId())) {
    Invalidate();
  }
}

void NativePasskeyController::CeremonyTabGone() {
  Invalidate();
}

// ---------------------------------------------------------------- broker

void NativePasskeyController::Reply(base::DictValue result) {
  if (!socket_.is_valid()) {
    return;
  }
  const auto response = base::WriteJson(result).value_or("{}");
  if (send(socket_.get(), response.data(), response.size(),
           MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
    socket_.reset();
    Invalidate();
    // Finish outside any observer or message callback that called Reply.
    base::SequencedTaskRunner::GetCurrentDefault()->PostTask(
        FROM_HERE, base::BindOnce(&NativePasskeyController::Finish,
                                  weak_factory_.GetWeakPtr()));
  }
}

base::DictValue NativePasskeyController::Status() const {
  auto result =
      MakeStatus(socket_.is_valid() && PinnedAdapter() ? "ready"
                                                            : "not_ready")
          .Set("adapter_pinned", PinnedAdapter())
          .Set("extension_version", Version())
          .Set("protected_agents", static_cast<int>(protected_agents_.size()))
          .Set("gate_busy", gate_ != Gate::kOff);
  if (!ceremony_) {
    result.Set("ceremony", base::Value());
    return result;
  }
  const auto& c = *ceremony_;
  const char* gate = gate_ == Gate::kOff        ? "off"
                     : gate_ == Gate::kReady    ? "ready"
                     : gate_ == Gate::kReleasing ? "releasing"
                     : gate_ == Gate::kKilling  ? "stopping_worker"
                                                : "arming";
  const auto now = base::TimeTicks::Now();
  const auto deadline = c.requested ? c.expires : c.arm_expires;
  result.Set(
      "ceremony",
      base::DictValue()
          .Set("kind", c.kind)
          .Set("agent", c.agent)
          .Set("session", c.session)
          .Set("target", c.target)
          .Set("origin", c.origin)
          .Set("gate", c.kind == "login" ? gate : "off")
          .Set("stage", c.stage)
          .Set("prompt_state", c.prompt_state)
          .Set("candidate_count", static_cast<int>(c.candidates.size()))
          .Set("signing_permit_consumed", c.signed_once)
          .Set("registration", c.registration)
          .Set("default_vault_matches", c.default_vault_matches)
          .Set("invalidation_site", c.invalidation_site)
          .Set("expires_in_ms",
               static_cast<int>(std::max<int64_t>(
                   0, (deadline - now).InMilliseconds()))));
  return result;
}

base::DictValue NativePasskeyController::ProtectAgents(
    const base::DictValue& arguments) {
  const auto* agents = arguments.FindList("agents");
  if (!agents || agents->size() > 256) {
    return MakeStatus("invalid_request");
  }
  std::set<std::string> next;
  for (const auto& value : *agents) {
    if (!value.is_string() || value.GetString().empty() ||
        value.GetString().size() > 128) {
      return MakeStatus("invalid_request");
    }
    next.insert(value.GetString());
  }
  protected_agents_ = std::move(next);
  return MakeStatus("ok").Set("protected_agents",
                                   static_cast<int>(protected_agents_.size()));
}

base::DictValue NativePasskeyController::Arm(const base::DictValue& arguments) {
  const auto kind = Text(arguments, "kind");
  if (kind != "login" && kind != "register") {
    return MakeStatus("invalid_request");
  }
  if (ceremony_) {
    return MakeStatus("busy");
  }
  if (gate_ != Gate::kOff || !PinnedAdapter() || !socket_.is_valid()) {
    return MakeStatus("not_ready");
  }
  const auto agent = Text(arguments, "agent");
  const auto session = Text(arguments, "session");
  const auto target = Text(arguments, "target");
  auto* tab = SessionManager::FindTab(target);
  if (!OwnsTab(tab, agent, session)) {
    return MakeStatus("ownership_mismatch");
  }
  if (!protected_agents_.contains(agent)) {
    return MakeStatus("agent_not_protected");
  }
  auto* frame = tab->GetPrimaryMainFrame();
  if (!frame || tab->IsLoading() || ExtensionFrame(frame) ||
      frame->GetLastCommittedOrigin().scheme() != "https" ||
      frame->GetLastCommittedOrigin().Serialize() != Text(arguments, "origin")) {
    return MakeStatus("origin_mismatch");
  }
  auto ceremony = std::make_unique<Ceremony>();
  ceremony->kind = kind;
  if (kind == "register") {
    ceremony->account = Text(arguments, "account");
    ceremony->vault = Text(arguments, "vault");
    ceremony->vault_title = Text(arguments, "vault_title");
    if (ceremony->account.size() < 8 || ceremony->account.size() > 128 ||
        ceremony->vault.size() < 8 || ceremony->vault.size() > 128 ||
        ceremony->vault_title.empty() || ceremony->vault_title.size() > 256) {
      return MakeStatus("invalid_request");
    }
  }
  ceremony->agent = agent;
  ceremony->session = session;
  ceremony->target = target;
  ceremony->origin = Text(arguments, "origin");
  ceremony->armed_document = frame->GetWeakDocumentPtr();
  ceremony->arm_expires = base::TimeTicks::Now() + kArmLifetime;
  ceremony->expires = ceremony->arm_expires;
  ceremony->observer = std::make_unique<CeremonyObserver>(
      tab,
      base::BindRepeating(&NativePasskeyController::Navigation,
                          weak_factory_.GetWeakPtr()),
      base::BindRepeating(&NativePasskeyController::CeremonyTabGone,
                          weak_factory_.GetWeakPtr()));
  ceremony_ = std::move(ceremony);
  if (kind == "login") {
    StartGate();
  }
  return MakeStatus("armed");
}

base::DictValue NativePasskeyController::Inspect(
    const base::DictValue& arguments) {
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!OwnsTab(tab, Text(arguments, "agent"), Text(arguments, "session"))) {
    return MakeStatus("ownership_mismatch");
  }
  if (!ceremony_ || ceremony_->kind != "login" ||
      ceremony_->target != Text(arguments, "target") ||
      ceremony_->agent != Text(arguments, "agent") ||
      ceremony_->session != Text(arguments, "session")) {
    return MakeStatus("unsupported_prompt");
  }
  if (!PinnedAdapter() || gate_ != Gate::kReady || !WorkerAlive()) {
    return MakeStatus("stock_signing_gate_unavailable");
  }
  auto& request = *ceremony_;
  if (!request.requested) {
    return MakeStatus("waiting_for_request");
  }
  auto* document = request.armed_document.AsRenderFrameHostIfValid();
  auto* prompt = request.notification.AsRenderFrameHostIfValid();
  if (request.consumed || !document || document != tab->GetPrimaryMainFrame() ||
      tab->IsLoading() ||
      document->GetLastCommittedOrigin().Serialize() != request.origin ||
      base::TimeTicks::Now() > request.expires) {
    return MakeStatus("stale_request");
  }
  if (request.cancelled || !request.supported) {
    return MakeStatus("unsupported_prompt")
        .Set("prompt_state", request.prompt_state);
  }
  if (!prompt || !UsoFrame(prompt) ||
      content::WebContents::FromRenderFrameHost(prompt) != tab ||
      request.candidates.empty()) {
    return MakeStatus("prompt_pending")
        .Set("prompt_state", request.prompt_state);
  }
  return MakeStatus("ok")
      .Set("candidate_count", static_cast<int>(request.candidates.size()))
      .Set("candidates", request.candidates.Clone())
      .Set("origin", request.origin)
      .Set("rp_id", request.rp_id)
      .Set("extension_version", Version())
      .Set("request_handle", request.handle)
      .Set("identity_proven", true)
      .Set("candidate_total_known", true)
      .Set("signing_gated", true)
      .Set("agent", request.agent)
      .Set("session", request.session)
      .Set("target", request.target);
}

base::DictValue NativePasskeyController::Approve(
    const base::DictValue& arguments) {
  auto metadata = Inspect(arguments);
  if (Text(metadata, "status") != "ok") {
    return metadata;
  }
  auto& request = *ceremony_;
  const auto* identity = arguments.FindDict("candidate");
  if (request.delivery_pending || request.permit ||
      Text(arguments, "request_handle").empty() ||
      Text(arguments, "request_handle") != request.handle ||
      !identity) {
    return MakeStatus("refused");
  }
  // The broker names the granted entry; it must be listed exactly once.
  std::optional<size_t> chosen;
  for (size_t i = 0; i < request.candidates.size(); ++i) {
    if (request.candidates[i].GetDict() == *identity) {
      if (chosen) {
        return MakeStatus("refused");
      }
      chosen = i;
    }
  }
  if (!chosen || request.actions.size() != request.candidates.size()) {
    return MakeStatus("refused");
  }
  request.action = request.actions[*chosen].Clone();
  auto* frame = request.notification.AsRenderFrameHostIfValid();
  content::DevToolsAgentHost::GetOrCreateAll();
  auto host = content::DevToolsAgentHost::GetForId(
      frame->GetDevToolsFrameToken().ToString());
  if (!host) {
    return MakeStatus("prompt_target_unavailable");
  }
  if (host->GetBrowserContext() != profile_ ||
      host->GetURL() != frame->GetLastCommittedURL() ||
      host->GetType() != "iframe") {
    return MakeStatus("prompt_target_identity_mismatch");
  }
  if (action_host_ != host) {
    if (action_client_ && action_host_) {
      action_host_->DetachClient(action_client_.get());
    }
    action_client_ = std::make_unique<NativePasskeyGateClient>(
        weak_factory_.GetWeakPtr());
    action_host_ = host;
    if (!action_host_->AttachClient(action_client_.get())) {
      action_client_.reset();
      action_host_ = nullptr;
      return MakeStatus("prompt_debugger_busy");
    }
  }
  request.permit = true;
  request.delivery_pending = true;
  request.permit_expires = base::TimeTicks::Now() + kPermitLifetime;
  request.stage = "approved";
  // Fixed browser-owned invocation in the real extension document. No
  // caller-supplied script and no caption or coordinate match. The real Mojo
  // message must still consume the permit in Observe before it is forwarded.
  const auto action =
      base::WriteJson(base::DictValue()
                          .Set("name", "uso-click-entry")
                          .Set("data", request.action.Clone()))
          .value();
  const auto command =
      base::WriteJson(
          base::DictValue()
              .Set("id", 1)
              .Set("method", "Runtime.evaluate")
              .Set("params",
                   base::DictValue()
                       .Set("expression", "void chrome.runtime.sendMessage(" +
                                              action + ").catch(()=>{});")
                       .Set("returnByValue", false)
                       .Set("awaitPromise", false)))
          .value();
  action_host_->DispatchProtocolMessage(action_client_.get(),
                                        base::as_byte_span(command));
  return MakeStatus("delivery_pending");
}

base::DictValue NativePasskeyController::RegisterSave(
    const base::DictValue& arguments) {
  auto* tab = SessionManager::FindTab(Text(arguments, "target"));
  if (!OwnsTab(tab, Text(arguments, "agent"), Text(arguments, "session")) ||
      !ceremony_ || ceremony_->kind != "register" ||
      ceremony_->target != Text(arguments, "target") ||
      ceremony_->agent != Text(arguments, "agent") ||
      ceremony_->session != Text(arguments, "session")) {
    return MakeStatus("ownership_mismatch");
  }
  auto* frame = ceremony_->save_prompt.AsRenderFrameHostIfValid();
  if (!ceremony_->registration_started || ceremony_->registration_saved ||
      ceremony_->registration == "saving" || !frame ||
      !RegistrationScope(frame)) {
    return MakeStatus("registration_refused")
        .Set("registration", ceremony_->registration);
  }
  ceremony_->registration = "saving";
  const auto title = base::WriteJson(base::Value(ceremony_->vault_title))
                         .value_or("\"\"");
  // Fixed steps in the real save prompt: choose the granted vault when it is
  // not already the default, then Save. The Mojo save message is still
  // checked against the granted account and vault in Observe.
  const bool choose = !ceremony_->default_vault_matches;
  const std::u16string open_menu =
      u"(()=>{const r=document.querySelector('[data-testid=save-passkey]');"
      u"const b=r?.querySelector('button[aria-haspopup]');"
      u"if(!b)return 'vault_menu_unavailable';"
      // The real vault menu opens on a pointer press and ignores click().
      u"const o={bubbles:true,cancelable:true,button:0,pointerType:'mouse',"
      u"isPrimary:true};b.dispatchEvent(new PointerEvent('pointerdown',o));"
      u"b.dispatchEvent(new PointerEvent('pointerup',o));"
      u"return 'vault_menu_opened';})()";
  const std::u16string select = base::UTF8ToUTF16(
      "(()=>{const t=" + title +
      ";const n=[...document.querySelectorAll('button,[role=option],"
      "[role=menuitem],[role=menuitemcheckbox],[role=menuitemradio]')]"
      ".filter(e=>e.getClientRects().length&&"
      "e.textContent.trim()===t);if(n.length!==1)return "
      "'vault_option_unavailable';"
      // 1Password's MenuList entries select on mouseup (extension 8.12.44.33),
      // not on click.
      "const o={bubbles:true,cancelable:true,button:0,pointerType:'mouse',"
      "isPrimary:true};n[0].dispatchEvent(new PointerEvent('pointerdown',o));"
      "n[0].dispatchEvent(new MouseEvent('mousedown',o));"
      "n[0].dispatchEvent(new PointerEvent('pointerup',o));"
      "n[0].dispatchEvent(new MouseEvent('mouseup',o));"
      "return 'vault_selected';})()");
  // Save only when the prompt shows the granted vault as selected: the live
  // run showed a menu entry can ignore a scripted click.
  const std::u16string confirm = base::UTF8ToUTF16(
      "(()=>{const t=" + title +
      ";const b=document.querySelector('[data-testid=save-passkey]')"
      "?.querySelector('button[aria-haspopup]');if(!b)return "
      "'vault_not_selected';const l=[...b.querySelectorAll('*')].filter(e=>"
      "!e.children.length&&e.textContent.trim()).map(e=>e.textContent.trim());"
      "return l.length&&l[l.length-1]===t?'vault_confirmed':"
      "'vault_not_selected';})()");
  const std::u16string save =
      u"(()=>{const b=document.querySelector("
      u"'[data-testid=save-new-vault-item]');"
      u"if(!b||b.disabled)return 'save_unavailable';b.click();"
      u"return 'save_clicked';})()";
  ceremony_->register_steps.clear();
  if (choose) {
    ceremony_->register_steps = {open_menu, select, confirm, save};
  } else {
    ceremony_->register_steps = {save};
  }
  RegisterStep(0);
  return MakeStatus("registration_ui_pending");
}

void NativePasskeyController::RegisterStep(size_t index) {
  if (!ceremony_ || ceremony_->registration != "saving" ||
      index >= ceremony_->register_steps.size()) {
    return;
  }
  auto* frame = ceremony_->save_prompt.AsRenderFrameHostIfValid();
  if (!frame || !RegistrationScope(frame)) {
    ceremony_->registration = "failed:prompt_gone";
    return;
  }
  frame->ExecuteJavaScriptInIsolatedWorld(
      ceremony_->register_steps[index],
      base::BindOnce(&NativePasskeyController::RegisterStepDone,
                     weak_factory_.GetWeakPtr(), index),
      ISOLATED_WORLD_ID_CHROME_INTERNAL);
}

void NativePasskeyController::RegisterStepDone(size_t index,
                                               base::Value value) {
  if (!ceremony_ || ceremony_->registration != "saving") {
    return;
  }
  const auto* text = value.GetIfString();
  const std::string state = text ? *text : "ui_failed";
  if (state != "vault_menu_opened" && state != "vault_selected" &&
      state != "vault_confirmed" && state != "save_clicked") {
    ceremony_->registration = "failed:" + state;
    return;
  }
  if (index + 1 < ceremony_->register_steps.size()) {
    base::SequencedTaskRunner::GetCurrentDefault()->PostDelayedTask(
        FROM_HERE,
        base::BindOnce(&NativePasskeyController::RegisterStep,
                       weak_factory_.GetWeakPtr(), index + 1),
        base::Milliseconds(500));
  }
}

void NativePasskeyController::Finish() {
  if (!ceremony_) {
    return;
  }
  if (action_client_ && action_host_) {
    action_host_->DetachClient(action_client_.get());
  }
  action_client_.reset();
  action_host_ = nullptr;
  // Keep tracking the prompt's ports until they close: a prompt that outlives
  // its ceremony stays under the protected-tab refusal in Observe instead of
  // becoming stock traffic that could still select or save a passkey. Only
  // forget what they were waiting for in this ceremony.
  for (auto& [id, channel] : channels_) {
    channel.pending.clear();
    channel.generation = 0;
  }
  ceremony_.reset();
  ReleaseGate();
}

void NativePasskeyController::Poll() {
  VerifyAdapter();
  const auto now = base::TimeTicks::Now();
  if (gate_ == Gate::kStarting || gate_ == Gate::kAttaching) {
    ArmSigningGate();
    if (now > gate_deadline_ && gate_ != Gate::kReady) {
      Invalidate();
      ReleaseGate();
    }
  }
  if (gate_ == Gate::kReleasing && now > gate_deadline_) {
    KillWorker();
  }
  if (gate_ == Gate::kKilling) {
    if (!WorkerAlive()) {
      // The worker that held the refused call is gone. Detaching now cannot
      // resume it, and it removes the gate before the worker restarts.
      if (gate_host_ && gate_client_) {
        gate_host_->DetachClient(gate_client_.get());
      }
      ResetGate();
    } else if (now > gate_deadline_) {
      // Fail closed: keep the client (and the paused call) until exit.
      LOG(ERROR) << "native passkey: 1Password worker did not stop";
      retired_.push_back(std::move(gate_client_));
      gate_host_ = nullptr;
      gate_ = Gate::kOff;
      adapter_verified_ = false;
      adapter_checked_ = true;
    }
  }
  if (ceremony_) {
    auto& c = *ceremony_;
    if (gate_ == Gate::kReady && !WorkerAlive()) {
      Invalidate();
    }
    if (!c.cancelled && !c.requested && !c.registration_started &&
        now > c.arm_expires) {
      Invalidate();
    }
    if (!c.cancelled && (c.requested || c.registration_started) &&
        now > c.expires) {
      Invalidate();
    }
    if (c.delivery_pending && now > c.permit_expires) {
      c.delivery_pending = false;
      c.permit = false;
      Invalidate();
      Reply(MakeStatus("approval_delivery_unknown"));
    }
    if (c.signing_pending && now > c.signing_expires) {
      c.signing_pending = false;
    }
    if (c.delivery_pending) {
      return;
    }
  }
  if (!socket_.is_valid()) {
    return;
  }
  std::array<char, 8192> bytes;
  const ssize_t count = recv(socket_.get(), bytes.data(), bytes.size(),
                             MSG_DONTWAIT | MSG_TRUNC);
  if (count < 0) {
    return;
  }
  if (!count) {
    // Broker gone: end any ceremony. Polling continues so gate release and
    // worker stop still complete; no new request can arrive.
    socket_.reset();
    Invalidate();
    Finish();
    return;
  }
  auto args = count < static_cast<ssize_t>(bytes.size())
                  ? base::JSONReader::ReadDict(
                        std::string_view(bytes.data(), count),
                        base::JSON_PARSE_RFC)
                  : std::nullopt;
  if (!args) {
    Reply(MakeStatus("invalid_request"));
    return;
  }
  const auto operation = Text(*args, "operation");
  base::DictValue result;
  if (operation == "status") {
    result = Status();
  } else if (operation == "protect-agents") {
    result = ProtectAgents(*args);
  } else if (operation == "arm") {
    result = Arm(*args);
  } else if (operation == "inspect") {
    result = Inspect(*args);
  } else if (operation == "approve") {
    result = Approve(*args);
  } else if (operation == "register-save") {
    result = RegisterSave(*args);
  } else if (operation == "finish" || operation == "cancel") {
    Invalidate();
    Finish();
    result = MakeStatus("finished");
  } else {
    result = MakeStatus("unsupported_operation");
  }
  if (Text(result, "status") != "delivery_pending") {
    Reply(std::move(result));
  }
}

// ---------------------------------------------------------------- messages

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
  // JC's own tabs, unprotected agents and extension pages stay untracked
  // (stock behavior) unless they are the ceremony tab.
  if (!tab || (!ProtectedTab(tab) && !InCeremonyTab(frame))) {
    return;
  }
  if (channels_.size() >= 1024) {
    std::erase_if(channels_, [](const auto& entry) {
      return !entry.second.document.AsRenderFrameHostIfValid();
    });
  }
  Channel channel;
  channel.document = frame->GetWeakDocumentPtr();
  channel.uso = UsoFrame(frame);
  channel.notification = NotificationFrame(frame);
  channels_.insert_or_assign(port.GetChannelId(), std::move(channel));
}

void NativePasskeyController::Closed(const extensions::PortId& port) {
  channels_.erase(port.GetChannelId());
  // The page's credential request channel stays open until 1Password
  // answers it. Its closure before selection ends the request.
  if (ceremony_ && ceremony_->requested && !ceremony_->consumed &&
      ceremony_->request_port.GetChannelId() == port.GetChannelId()) {
    Invalidate();
  }
}

bool NativePasskeyController::Observe(const extensions::ChannelEndpoint& source,
                                      const extensions::PortId& port,
                                      const extensions::Message& message) {
  auto it = channels_.find(port.GetChannelId());
  const bool live = ceremony_ && !ceremony_->cancelled &&
                    (ceremony_->requested || ceremony_->registration_started);
  if (it == channels_.end() && !live) {
    return true;  // Stock behavior.
  }
  const bool background = Background(source);
  if (message.format() != extensions::mojom::SerializationFormat::kJson ||
      message.data().size() > 16 * 1024 * 1024) {
    if (it == channels_.end()) {
      return true;
    }
    if (InCeremonyTab(it->second.document.AsRenderFrameHostIfValid())) {
      Invalidate();
    }
    return false;
  }
  const auto envelope =
      base::JSONReader::ReadDict(message.data(), base::JSON_PARSE_RFC);
  const std::string name = envelope ? Text(*envelope, "name") : std::string();
  const std::string type = envelope ? Text(*envelope, "type") : std::string();

  // A live login ceremony ends on any lock, item or account change, and when
  // the 1Password worker it pinned is replaced.
  if (live && ceremony_->kind == "login") {
    if (type == "b5x-locked" || type == "native-lock-state" ||
        type == "passkey-locked" ||
        (background && (name == "items-updated" ||
                        name == "accounts-and-vaults-changed" ||
                        name == "lock-state-changed"))) {
      Invalidate();
    }
    if (background && worker_ && source.GetWorkerId() != *worker_) {
      Invalidate();
    }
  }
  if (it == channels_.end()) {
    return true;
  }
  auto& channel = it->second;
  auto* frame = channel.document.AsRenderFrameHostIfValid();
  auto* tab = frame ? content::WebContents::FromRenderFrameHost(frame) : nullptr;
  if (!tab) {
    return false;
  }
  if (!envelope) {
    // Stock 1Password messages are JSON objects.
    if (InCeremonyTab(frame)) {
      Invalidate();
    }
    return false;
  }
  auto* actual = source.is_for_render_frame() ? source.GetRenderFrameHost()
                                              : nullptr;
  const bool from_renderer = !background && port.is_opener;
  if (from_renderer && actual != frame) {
    if (InCeremonyTab(frame)) {
      Invalidate();
    }
    return false;
  }
  if (InCeremonyTab(frame)) {
    return ObserveCeremony(channel, from_renderer ? actual : frame, port,
                           !from_renderer, *envelope, message.data().size());
  }
  if (!from_renderer) {
    return true;
  }
  // Protected agent tab outside its ceremony: no 1Password passkey use.
  if (PasskeyOperation(name, type)) {
    return false;
  }
  if (name == "uso-click-entry") {
    const auto* data = envelope->FindDict("data");
    if (!data || Text(*data, "type") == "passkey") {
      return false;
    }
  }
  return true;
}

bool NativePasskeyController::ObserveLoginReply(
    Channel& channel,
    content::RenderFrameHost* frame,
    const base::DictValue& envelope) {
  auto& request = *ceremony_;
  if (channel.generation != request.candidate_generation) {
    return false;  // Superseded reply.
  }
  const auto type = Text(envelope, "type");
  request.candidates.clear();
  request.actions.clear();
  request.action.clear();
  request.permit = false;
  request.notification = frame->GetWeakDocumentPtr();
  const auto* result = envelope.FindDict("data");
  const auto* data = result ? result->FindDict("data") : nullptr;
  const auto* state = data ? data->FindDict("state") : nullptr;
  const auto* entries = state ? state->FindList("data") : nullptr;
  const bool valid =
      channel.uso && !request.cancelled && gate_ == Gate::kReady &&
      WorkerAlive() && request.supported && !request.consumed &&
      type == "Success" && result && result->FindBool("ok").value_or(false) &&
      state && Text(*state, "type") == "entry-list" &&
      !state->Find("fillSessionState") && entries && entries->size() <= 32;
  if (!valid) {
    request.prompt_state =
        type != "Success"                                    ? "configuration_error"
        : !result || !result->FindBool("ok").value_or(false) ? "configuration_not_ok"
        : !state || Text(*state, "type") != "entry-list"
            ? "entry_list_unavailable"
        : state->Find("fillSessionState")      ? "continuation_state"
        : !entries || entries->size() > 32     ? "entry_list_invalid"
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
    const auto title = Text(*d, "title");
    const auto username = Text(*d, "subtitle");
    if (!item || title.empty() || title.size() > 1024 || username.empty() ||
        username.size() > 1024 || !SupportedMediation(Text(*d, "mediation"))) {
      request.prompt_state = "passkey_entry_invalid";
      request.supported = false;
      break;
    }
    auto candidate =
        base::DictValue().Set("title", title).Set("username", username);
    for (const auto& [input, output] :
         {std::pair{"accountUuid", "account_id"},
          {"vaultUuid", "vault_id"},
          {"itemUuid", "item_id"}}) {
      const auto value = Text(*item, input);
      if (value.empty() || value.size() > 128) {
        request.prompt_state = "item_identity_incomplete";
        request.supported = false;
      }
      candidate.Set(output, value);
    }
    request.candidates.Append(std::move(candidate));
    // Reuse the entire authenticated entry as the stock action payload.
    request.actions.push_back(e->Clone());
  }
  if (request.supported) {
    request.prompt_state =
        request.candidates.empty() ? "no_passkey_entries" : "ready";
    if (!request.candidates.empty()) {
      request.stage = "prompt_ready";
    }
  }
  return true;
}

bool NativePasskeyController::ObserveCeremony(
    Channel& channel,
    content::RenderFrameHost* actual,
    const extensions::PortId& port,
    bool background,
    const base::DictValue& envelope,
    size_t size) {
  auto& c = *ceremony_;
  auto* tab = SessionManager::FindTab(c.target);
  const auto name = Text(envelope, "name");
  const auto type = Text(envelope, "type");
  if (c.cancelled) {
    // A cancelled ceremony keeps its tab closed to passkey use until the
    // broker finishes it.
    return !PasskeyOperation(name, type) && name != "uso-click-entry";
  }
  if (background) {
    if (size > kMaxRendererMessage && !channel.pending.empty()) {
      Invalidate();
      return false;
    }
    const std::string pending = std::exchange(channel.pending, {});
    if (c.kind == "login" && pending == "uso-configuration") {
      return ObserveLoginReply(channel, actual, envelope);
    }
    if (c.kind == "register" && pending == "create-credential") {
      const auto* data = envelope.FindDict("data");
      c.registration_completed = c.registration_saved && type == "Success" &&
                                 data &&
                                 Text(*data, "type") == "create-credential-success";
      c.registration = c.registration_completed ? "completed" : "failed:create";
      c.stage = "done";
      return true;
    }
    if (c.kind == "register" && channel.notification && type == "new-passkey-data") {
      // 1Password hands the save prompt its data: this is the prompt to drive.
      auto* prompt = channel.document.AsRenderFrameHostIfValid();
      if (c.registration_started && RegistrationScope(prompt)) {
        c.save_prompt = channel.document;
      }
      const auto* data = envelope.FindDict("data");
      const auto* selected =
          data ? data->FindDict("defaultSuggestedVaultId") : nullptr;
      c.default_vault_matches = selected &&
                                Text(*selected, "accountUuid") == c.account &&
                                Text(*selected, "vaultUuid") == c.vault;
    }
    return true;
  }
  if (size > kMaxRendererMessage) {
    Invalidate();
    return false;
  }
  auto* document = c.armed_document.AsRenderFrameHostIfValid();
  if (c.kind == "login") {
    if (name == "get-credential") {
      // Only the armed document's own request can begin the ceremony.
      if (c.requested || !document || actual != document ||
          !tab || document != tab->GetPrimaryMainFrame() ||
          !OwnsTab(tab, c.agent, c.session) || ExtensionFrame(actual) ||
          actual->GetLastCommittedOrigin().Serialize() != c.origin ||
          !PinnedAdapter() || gate_ != Gate::kReady || !WorkerAlive()) {
        if (c.requested) {
          Invalidate();
        }
        return false;
      }
      const auto* data = envelope.FindDict("data");
      const auto* key = data ? data->FindDict("publicKey") : nullptr;
      c.request_port = port;
      c.rp_id = key ? Text(*key, "rpId") : std::string();
      if (c.rp_id.empty()) {
        c.rp_id = actual->GetLastCommittedOrigin().host();
      }
      c.handle = base::UnguessableToken::Create().ToString();
      c.expires = base::TimeTicks::Now() + kRequestLifetime;
      c.supported = key && data && SupportedMediation(Text(*data, "mediation")) &&
                    actual->GetLastCommittedOrigin().scheme() == "https" &&
                    c.rp_id == actual->GetLastCommittedOrigin().host();
      c.requested = true;
      c.stage = "requested";
      c.prompt_state = "configuration_pending";
      if (!c.supported) {
        c.prompt_state = "request_unsupported";
        Invalidate();
        return false;
      }
      return true;
    }
    if (!c.requested) {
      // Before the request: same rules as any protected agent tab.
      return !PasskeyOperation(name, type) && name != "uso-click-entry";
    }
    if (!LoginPromptScope(actual)) {
      return false;
    }
    if (name == "uso-click-entry") {
      const auto* action = envelope.FindDict("data");
      if (!channel.uso || actual != c.notification.AsRenderFrameHostIfValid() ||
          !c.permit || !c.delivery_pending ||
          base::TimeTicks::Now() > c.permit_expires || !action ||
          *action != c.action || envelope.size() != 2) {
        return false;
      }
      // Consume at the actual renderer message boundary, before dispatch.
      c.permit = false;
      c.consumed = true;
      c.signing_pending = true;
      c.signing_expires = base::TimeTicks::Now() + kSigningLease;
      c.delivery_pending = false;
      c.stage = "signing";
      Reply(MakeStatus("approved"));
      return true;
    }
    if (name == "uso-configuration" && channel.uso) {
      const auto* data = envelope.FindDict("data");
      if (envelope.size() != 2 || !data || data->size() != 1 ||
          !data->FindBool("isFirstRender").has_value()) {
        Invalidate();
        return false;
      }
      if (c.consumed) {
        // Stock refreshes its pending UI after selection. This reply is
        // display only: it never refreshes eligibility or the lease.
        channel.pending = "uso-presentation";
        return true;
      }
      // Bind freshness when the query is sent, never when its reply arrives.
      channel.generation = ++c.candidate_generation;
      c.handle = base::UnguessableToken::Create().ToString();
      c.action.clear();
      c.actions.clear();
      c.candidates.clear();
      c.permit = false;
      c.prompt_state = "configuration_pending";
      channel.pending = name;
      return true;
    }
    if (PasskeyOperation(name, type)) {
      return false;
    }
    if (name == "lock" || name == "lock-account" || name == "uso-dismiss" ||
        name == "uso-destroy-frame") {
      Invalidate();
      return name == "lock" || name == "lock-account";
    }
    return LoginPresentation(name);
  }
  // Registration.
  if (name == "create-credential") {
    const auto* data = envelope.FindDict("data");
    const auto* key = data ? data->FindDict("publicKey") : nullptr;
    const auto* rp = key ? key->FindDict("rp") : nullptr;
    if (c.registration_started || !document || actual != document || !tab ||
        document != tab->GetPrimaryMainFrame() ||
        !OwnsTab(tab, c.agent, c.session) || !rp ||
        Text(*rp, "id") != actual->GetLastCommittedOrigin().host() ||
        actual->GetLastCommittedOrigin().Serialize() != c.origin) {
      return false;
    }
    c.registration_started = true;
    c.registration = "prompt";
    c.stage = "requested";
    c.expires = base::TimeTicks::Now() + kRequestLifetime;
    channel.pending = name;
    return true;
  }
  if (!c.registration_started) {
    return !PasskeyOperation(name, type) && name != "uso-click-entry";
  }
  if (!RegistrationScope(actual)) {
    return false;
  }
  if (channel.notification) {
    c.save_prompt = actual->GetWeakDocumentPtr();
    if (type == "new-passkey-save") {
      const auto* data = envelope.FindDict("data");
      const auto* destination = data ? data->FindDict("accountVaultUuid") : nullptr;
      if (c.registration_saved || envelope.size() != 2 || !data ||
          data->size() != 1 || !destination || destination->size() != 2 ||
          Text(*destination, "accountUuid") != c.account ||
          Text(*destination, "vaultUuid") != c.vault) {
        return false;
      }
      c.registration_saved = true;
      return true;
    }
    if (PasskeyOperation(name, type)) {
      return false;
    }
    return type == "passkey-unlocked" || type == "passkey-locked" ||
           type == "pm-health-check-response" ||
           RegistrationPresentation(name);
  }
  if (PasskeyOperation(name, type) || name == "uso-click-entry") {
    return false;
  }
  return RegistrationPresentation(name) || LoginPresentation(name);
}

// ---------------------------------------------------------------- gate

void NativePasskeyController::StartGate() {
  if (gate_ != Gate::kOff) {
    return;
  }
  gate_ = Gate::kStarting;
  gate_deadline_ = base::TimeTicks::Now() + kGateStartLimit;
  gate_paused_ = false;
  gate_resumed_ = false;
  const auto workers = extensions::ProcessManager::Get(profile_)
                           ->GetServiceWorkersForExtension(kExtension);
  if (workers.empty()) {
    // Wake the idle 1Password worker; the attached gate keeps it alive.
    const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                                ->enabled_extensions()
                                .GetByID(kExtension);
    auto* context = extensions::util::GetServiceWorkerContextForExtensionId(
        kExtension, profile_);
    if (extension && context) {
      context->StartWorkerForScope(
          extension->url(),
          blink::StorageKey::CreateFirstParty(extension->origin()),
          base::DoNothing(), base::DoNothing());
    }
  }
  ArmSigningGate();
}

void NativePasskeyController::ArmSigningGate() {
  if (gate_ != Gate::kStarting || !PinnedAdapter()) {
    return;
  }
  const auto workers = extensions::ProcessManager::Get(profile_)
                           ->GetServiceWorkersForExtension(kExtension);
  if (workers.size() != 1 || !workers.front().start_token) {
    return;
  }
  auto host = content::DevToolsAgentHost::GetForServiceWorker(
      extensions::util::GetServiceWorkerContextForExtensionId(kExtension,
                                                              profile_),
      workers.front().version_id);
  if (!host || host->GetBrowserContext() != profile_ ||
      host->GetType() != "service_worker" ||
      host->GetURL() !=
          GURL(std::string("chrome-extension://") + kExtension +
               "/background/background.js")) {
    return;
  }
  if (host->IsAttached()) {
    // Another debugger client could resume a refused call.
    Invalidate();
    ReleaseGate();
    return;
  }
  worker_ = workers.front();
  if (Fixture()) {
    caller_line_ = 64; caller_column_ = 49; caller_end_column_ = 73;
    gate_line_ = 62; gate_column_ = 36; gate_end_column_ = 43;
  } else if (Version() == "8.12.44.33") {
    caller_line_ = 87; caller_column_ = 628894; caller_end_column_ = 628973;
    gate_line_ = 33; gate_column_ = 75841; gate_end_column_ = 75908;
  } else {
    caller_line_ = 87; caller_column_ = 614566; caller_end_column_ = 614645;
    gate_line_ = 34; gate_column_ = 76167; gate_end_column_ = 76232;
  }
  gate_host_ = host;
  gate_client_ =
      std::make_unique<NativePasskeyGateClient>(weak_factory_.GetWeakPtr());
  if (!gate_host_->AttachClient(gate_client_.get())) {
    gate_client_.reset();
    gate_host_ = nullptr;
    Invalidate();
    gate_ = Gate::kOff;
    return;
  }
  gate_ = Gate::kAttaching;
  // Never inspect scopes, arguments, credentials, script source or WebAuthn.
  // Admission stays disabled until the pinned pre-call breakpoint resolves.
  GateCommand(1, "Debugger.enable", base::DictValue());
}

void NativePasskeyController::GateCommand(int id,
                                          const std::string& method,
                                          base::DictValue params) {
  if (!gate_host_ || !gate_client_) {
    return;
  }
  const auto json = base::WriteJson(base::DictValue()
                                        .Set("id", id)
                                        .Set("method", method)
                                        .Set("params", std::move(params)))
                        .value();
  gate_host_->DispatchProtocolMessage(gate_client_.get(),
                                      base::as_byte_span(json));
}

void NativePasskeyController::ReleaseGate() {
  switch (gate_) {
    case Gate::kOff:
    case Gate::kReleasing:
    case Gate::kKilling:
      return;
    case Gate::kStarting:
      ResetGate();
      return;
    case Gate::kAttaching:
    case Gate::kReady:
      if (gate_paused_) {
        KillWorker();
        return;
      }
      // Deactivate first. A pause that happened before this command is
      // reported before its reply, so the reply tells us it is safe to detach.
      gate_ = Gate::kReleasing;
      gate_deadline_ = base::TimeTicks::Now() + kGateReleaseLimit;
      GateCommand(5, "Debugger.setBreakpointsActive",
                  base::DictValue().Set("active", false));
      return;
  }
}

void NativePasskeyController::KillWorker() {
  if (gate_ == Gate::kKilling) {
    return;
  }
  gate_ = Gate::kKilling;
  gate_deadline_ = base::TimeTicks::Now() + kWorkerStopLimit;
  // Clear the gate so a restarted worker never inherits it, mark the paused
  // call for termination, then stop the worker. No resume is ever sent.
  if (!gate_breakpoint_.empty()) {
    GateCommand(7, "Debugger.removeBreakpoint",
                base::DictValue().Set("breakpointId", gate_breakpoint_));
  }
  GateCommand(8, "Debugger.setBreakpointsActive",
              base::DictValue().Set("active", false));
  GateCommand(6, "Runtime.terminateExecution", base::DictValue());
  const auto* extension = extensions::ExtensionRegistry::Get(profile_)
                              ->enabled_extensions()
                              .GetByID(kExtension);
  auto* context = extensions::util::GetServiceWorkerContextForExtensionId(
      kExtension, profile_);
  if (extension && context) {
    context->StopAllServiceWorkersForStorageKey(
        blink::StorageKey::CreateFirstParty(extension->origin()));
  }
}

void NativePasskeyController::ResetGate() {
  gate_client_.reset();
  gate_host_ = nullptr;
  gate_ = Gate::kOff;
  gate_paused_ = false;
  gate_resumed_ = false;
  gate_script_.clear();
  gate_breakpoint_.clear();
  worker_.reset();
}

bool NativePasskeyController::WorkerAlive() const {
  if (!worker_ || !worker_->start_token) {
    return false;
  }
  const auto workers = extensions::ProcessManager::Get(profile_)
                           ->GetServiceWorkersForExtension(kExtension);
  return workers.size() == 1 && workers.front() == *worker_ &&
         workers.front().start_token == worker_->start_token;
}

bool NativePasskeyController::AuthorizedCaller(
    const base::DictValue& params) const {
  auto has_caller = [this](const base::ListValue* frames, bool synchronous) {
    if (!frames) {
      return false;
    }
    for (const auto& value : *frames) {
      const auto* frame = value.GetIfDict();
      const auto* location =
          synchronous && frame ? frame->FindDict("location") : frame;
      if (location && Text(*location, "scriptId") == gate_script_ &&
          location->FindInt("lineNumber") == caller_line_ &&
          location->FindInt("columnNumber").value_or(-1) >= caller_column_ &&
          location->FindInt("columnNumber").value_or(-1) <=
              caller_end_column_) {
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
  if (!ceremony_ || gate_ != Gate::kReady || !WorkerAlive() ||
      !PinnedAdapter()) {
    return false;
  }
  auto& c = *ceremony_;
  auto* tab = SessionManager::FindTab(c.target);
  auto* document = c.armed_document.AsRenderFrameHostIfValid();
  auto* prompt = c.notification.AsRenderFrameHostIfValid();
  if (c.kind == "login" && c.signing_pending && c.consumed && !c.cancelled &&
      !c.signed_once && c.supported && !c.action.empty() && document &&
      prompt && tab && !tab->IsLoading() &&
      document == tab->GetPrimaryMainFrame() &&
      content::WebContents::FromRenderFrameHost(prompt) == tab &&
      OwnsTab(tab, c.agent, c.session) &&
      document->GetLastCommittedOrigin().Serialize() == c.origin &&
      base::TimeTicks::Now() <= c.expires &&
      base::TimeTicks::Now() <= c.signing_expires) {
    c.signing_pending = false;
    c.signed_once = true;
    return true;
  }
  return false;
}

void NativePasskeyController::DispatchProtocolMessage(
    content::DevToolsAgentHost* host,
    base::span<const uint8_t> message) {
  if (host != gate_host_.get()) {
    return;  // Action host replies carry nothing we need.
  }
  const auto packet = base::JSONReader::ReadDict(
      std::string_view(reinterpret_cast<const char*>(message.data()),
                       message.size()),
      base::JSON_PARSE_RFC);
  if (!packet) {
    Invalidate();
    KillWorker();
    return;
  }
  const auto id = packet->FindInt("id");
  if (gate_ == Gate::kKilling) {
    if (Text(*packet, "method") == "Debugger.paused") {
      gate_paused_ = true;  // Never resumed; the worker is being stopped.
    }
    return;
  }
  if (packet->Find("error")) {
    Invalidate();
    if (gate_ == Gate::kReleasing || gate_paused_) {
      KillWorker();
    } else {
      ReleaseGate();
    }
    return;
  }
  if (id == 5 && gate_ == Gate::kReleasing) {
    if (gate_paused_) {
      KillWorker();
      return;
    }
    gate_host_->DetachClient(gate_client_.get());
    ResetGate();
    return;
  }
  if (id == 1 && gate_ == Gate::kAttaching) {
    GateCommand(4, "Debugger.setAsyncCallStackDepth",
                base::DictValue().Set("maxDepth", 32));
    return;
  }
  if (id == 4 && gate_ == Gate::kAttaching) {
    GateCommand(2, "Debugger.setBreakpointByUrl",
                base::DictValue()
                    .Set("url", gate_host_->GetURL().spec())
                    .Set("lineNumber", gate_line_)
                    .Set("columnNumber", gate_column_));
    return;
  }
  if (id == 2 && gate_ == Gate::kAttaching) {
    const auto* result = packet->FindDict("result");
    const auto* locations = result ? result->FindList("locations") : nullptr;
    const auto* location = locations && locations->size() == 1
                               ? locations->front().GetIfDict()
                               : nullptr;
    if (locations && locations->empty() && result &&
        !Text(*result, "breakpointId").empty()) {
      gate_breakpoint_ = Text(*result, "breakpointId");
      return;  // Resolves later.
    }
    if (!location || location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        Text(*location, "scriptId").empty() ||
        Text(*result, "breakpointId").empty()) {
      Invalidate();
      ReleaseGate();
      return;
    }
    gate_script_ = Text(*location, "scriptId");
    gate_breakpoint_ = Text(*result, "breakpointId");
    gate_ = Gate::kReady;
    return;
  }
  const auto method = Text(*packet, "method");
  if (method == "Debugger.breakpointResolved" && gate_ == Gate::kAttaching) {
    const auto* params = packet->FindDict("params");
    const auto* location = params ? params->FindDict("location") : nullptr;
    if (!location || Text(*params, "breakpointId") != gate_breakpoint_ ||
        location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        Text(*location, "scriptId").empty()) {
      Invalidate();
      ReleaseGate();
      return;
    }
    gate_script_ = Text(*location, "scriptId");
    gate_ = Gate::kReady;
  } else if (method == "Debugger.paused") {
    gate_paused_ = true;
    const auto* params = packet->FindDict("params");
    const auto* frames = params ? params->FindList("callFrames") : nullptr;
    const auto* hits = params ? params->FindList("hitBreakpoints") : nullptr;
    const auto* frame =
        frames && !frames->empty() ? frames->front().GetIfDict() : nullptr;
    const auto* location = frame ? frame->FindDict("location") : nullptr;
    if (gate_ != Gate::kReady || !location ||
        Text(*location, "scriptId") != gate_script_ ||
        location->FindInt("lineNumber") != gate_line_ ||
        location->FindInt("columnNumber").value_or(-1) < gate_column_ ||
        location->FindInt("columnNumber").value_or(-1) > gate_end_column_ ||
        !hits || hits->size() != 1 || !hits->front().is_string() ||
        hits->front().GetString() != gate_breakpoint_ ||
        !AuthorizedCaller(*params) || !SigningAuthorized()) {
      // Refused: never resume. Stop the worker that holds this call.
      Invalidate();
      KillWorker();
      return;
    }
    gate_resumed_ = true;
    GateCommand(3, "Debugger.resume", base::DictValue());
  } else if (method == "Debugger.resumed") {
    gate_paused_ = false;
    if (!gate_resumed_) {
      // Someone else resumed a call at the gate.
      Invalidate();
      KillWorker();
      return;
    }
    gate_resumed_ = false;
    if (ceremony_ && ceremony_->signed_once) {
      ceremony_->stage = "signed";
    }
  } else if ((method == "Debugger.scriptParsed" && gate_ == Gate::kReady &&
              packet->FindDict("params") &&
              Text(*packet->FindDict("params"), "url") ==
                  gate_host_->GetURL().spec() &&
              Text(*packet->FindDict("params"), "scriptId") != gate_script_) ||
             (method == "Debugger.breakpointResolved" &&
              gate_ == Gate::kReady) ||
             method == "Debugger.globalObjectCleared" ||
             method == "Inspector.targetCrashed") {
    Invalidate();
    ReleaseGate();
  } else if (method == "Inspector.detached") {
    Invalidate();
    ResetGate();
  }
}

void NativePasskeyController::AgentHostClosed(
    content::DevToolsAgentHost* host) {
  if (host == action_host_.get()) {
    action_client_.reset();
    action_host_ = nullptr;
    return;
  }
  if (host == gate_host_.get()) {
    Invalidate();
    ResetGate();
  }
}

}  // namespace shuttle
