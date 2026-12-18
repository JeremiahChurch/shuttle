// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license in LICENSE.
#ifndef CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_
#define CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_

#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/files/scoped_file.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/devtools_agent_host_client.h"
#include "content/public/browser/weak_document_ptr.h"
#include "extensions/browser/service_worker/worker_id.h"
#include "extensions/common/api/messaging/port_id.h"
#include "extensions/common/mojom/message_port.mojom-shared.h"

class Profile;
namespace content {
class BrowserContext;
class NavigationHandle;
class RenderFrameHost;
class WebContents;
}  // namespace content
namespace extensions {
class ChannelEndpoint;
class Message;
struct MessagingEndpoint;
}  // namespace extensions

namespace shuttle {
class ShuttleService;
class CeremonyObserver;
class NativePasskeyGateClient;

// Lets a trusted vaultwire broker sign a lane in with, or save, one real
// 1Password passkey at a time in an agent tab, with the stock extension.
//
// The only transport is an inherited AF_UNIX SOCK_SEQPACKET descriptor named
// by --shuttle-native-passkey-fd. Without it the controller does nothing and
// Shuttle behaves exactly like a build without this file.
//
// Outside a ceremony 1Password is stock everywhere, except in tabs of agents
// the broker marked as protected: there 1Password passkey requests, passkey
// selection and passkey saving are refused unless they belong to the armed
// ceremony. During a ceremony only the ceremony tab is restricted; the
// signing gate (a browser-owned debugger client on the pinned extension
// worker) is attached for the ceremony and released after it.
class NativePasskeyController {
 public:
  NativePasskeyController(Profile* profile, ShuttleService* service);
  ~NativePasskeyController();
  NativePasskeyController(const NativePasskeyController&) = delete;
  NativePasskeyController& operator=(const NativePasskeyController&) = delete;

  static NativePasskeyController* ForContext(content::BrowserContext* context);
  // True when a broker transport is live in this browser process.
  static bool Enabled();
  // True while `contents` is the tab of an active ceremony. Lane CDP and MCP
  // access to that tab and its frames is refused for the ceremony.
  static bool CeremonyTab(content::WebContents* contents);
  // Target id of the active ceremony tab, or empty.
  static std::string CeremonyTarget();

  void Opened(const extensions::ChannelEndpoint& source,
              const extensions::PortId& port,
              const extensions::MessagingEndpoint& sender,
              const std::string& target,
              extensions::mojom::ChannelType channel_type,
              const std::string& name);
  void Closed(const extensions::PortId& port);
  bool Observe(const extensions::ChannelEndpoint& source,
               const extensions::PortId& port,
               const extensions::Message& message);

  void DispatchProtocolMessage(content::DevToolsAgentHost* host,
                               base::span<const uint8_t> message);
  void AgentHostClosed(content::DevToolsAgentHost* host);

 private:
  struct Channel {
    content::WeakDocumentPtr document;
    bool uso = false;
    bool notification = false;
    std::string pending;
    uint64_t generation = 0;
  };
  struct Ceremony {
    Ceremony();
    ~Ceremony();
    std::string kind;  // "login" or "register"
    std::string agent, session, target, origin;
    content::WeakDocumentPtr armed_document;
    base::TimeTicks arm_expires;
    std::string stage = "armed";
    int invalidation_site = 0;
    bool cancelled = false;
    // Login.
    bool requested = false;
    content::WeakDocumentPtr notification;
    extensions::PortId request_port;
    std::string rp_id, handle;
    base::ListValue candidates;
    // Stock click payload per candidate; `action` is the approved one.
    std::vector<base::DictValue> actions;
    base::DictValue action;
    uint64_t candidate_generation = 0;
    std::string prompt_state = "waiting_for_request";
    base::TimeTicks expires;
    bool supported = false;
    bool permit = false;
    base::TimeTicks permit_expires;
    bool delivery_pending = false;
    bool consumed = false;
    bool signing_pending = false;
    base::TimeTicks signing_expires;
    bool signed_once = false;
    // Registration.
    std::string account, vault, vault_title;
    content::WeakDocumentPtr save_prompt;
    bool registration_started = false;
    bool registration_saved = false;
    bool registration_completed = false;
    bool default_vault_matches = false;
    std::string registration = "not_started";
    std::vector<std::u16string> register_steps;
    std::unique_ptr<CeremonyObserver> observer;
  };
  enum class Gate { kOff, kStarting, kAttaching, kReady, kReleasing, kKilling };

  // Broker operations.
  void Poll();
  void Reply(base::DictValue result);
  base::DictValue Status() const;
  base::DictValue ProtectAgents(const base::DictValue& arguments);
  base::DictValue Arm(const base::DictValue& arguments);
  base::DictValue Inspect(const base::DictValue& arguments);
  base::DictValue Approve(const base::DictValue& arguments);
  base::DictValue RegisterSave(const base::DictValue& arguments);
  void RegisterStep(size_t index);
  void RegisterStepDone(size_t index, base::Value value);
  void Finish();

  // Scope.
  bool OwnsTab(content::WebContents* tab,
               const std::string& agent,
               const std::string& session) const;
  bool ProtectedTab(content::WebContents* tab) const;
  bool InCeremonyTab(content::RenderFrameHost* frame) const;
  bool LoginPromptScope(content::RenderFrameHost* frame) const;
  bool RegistrationScope(content::RenderFrameHost* frame) const;
  void Invalidate(int source_line = __builtin_LINE());
  void Navigation(content::NavigationHandle* navigation);
  void CeremonyTabGone();

  // Messages.
  bool ObserveCeremony(Channel& channel,
                       content::RenderFrameHost* actual,
                       const extensions::PortId& port,
                       bool background,
                       const base::DictValue& envelope,
                       size_t size);
  bool ObserveLoginReply(Channel& channel,
                         content::RenderFrameHost* frame,
                         const base::DictValue& envelope);

  // Signing gate.
  void StartGate();
  void ArmSigningGate();
  void ReleaseGate();
  void KillWorker();
  void ResetGate();
  void GateCommand(int id, const std::string& method, base::DictValue params);
  bool SigningAuthorized();
  bool AuthorizedCaller(const base::DictValue& params) const;
  bool WorkerAlive() const;

  // Extension pin.
  bool PinnedAdapter() const;
  void VerifyAdapter();
  std::string Version() const;

  raw_ptr<Profile> profile_;
  raw_ptr<ShuttleService> service_;
  base::ScopedFD socket_;
  base::RepeatingTimer timer_;
  std::map<extensions::ChannelId, Channel> channels_;
  std::set<std::string> protected_agents_;
  std::unique_ptr<Ceremony> ceremony_;

  Gate gate_ = Gate::kOff;
  base::TimeTicks gate_deadline_;
  std::optional<extensions::WorkerId> worker_;
  scoped_refptr<content::DevToolsAgentHost> gate_host_;
  std::unique_ptr<NativePasskeyGateClient> gate_client_;
  bool gate_paused_ = false;
  bool gate_resumed_ = false;
  std::string gate_script_, gate_breakpoint_;
  int gate_line_ = -1, gate_column_ = -1, gate_end_column_ = -1;
  int caller_line_ = -1, caller_column_ = -1, caller_end_column_ = -1;
  // Clients whose worker was stopped while a refused call was paused. They
  // are dropped only after the host closes, never detached (that resumes).
  std::vector<std::unique_ptr<NativePasskeyGateClient>> retired_;

  scoped_refptr<content::DevToolsAgentHost> action_host_;
  std::unique_ptr<NativePasskeyGateClient> action_client_;

  bool adapter_verified_ = false;
  bool adapter_checked_ = false;
  bool adapter_verifying_ = false;
  base::FilePath verified_path_;

  base::WeakPtrFactory<NativePasskeyController> weak_factory_{this};
};

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_
