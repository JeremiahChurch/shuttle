// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license in LICENSE.
#ifndef CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_
#define CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_

#include <map>
#include <string>
#include <vector>

#include "base/files/file_path.h"
#include "base/files/scoped_file.h"
#include "base/memory/raw_ptr.h"
#include "base/memory/weak_ptr.h"
#include "base/time/time.h"
#include "base/timer/timer.h"
#include "base/values.h"
#include "content/public/browser/weak_document_ptr.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/devtools_agent_host_client.h"
#include "content/public/browser/devtools_agent_host.h"
#include "content/public/browser/devtools_agent_host_client.h"
#include "extensions/common/api/messaging/port_id.h"
#include "extensions/browser/service_worker/worker_id.h"
#include "extensions/common/mojom/message_port.mojom-shared.h"

class Profile;
namespace content {
class WebContentsObserver;
class NavigationHandle;
class WebContents;
}  // namespace content
namespace content {
class BrowserContext;
}
namespace extensions {
class ChannelEndpoint;
class Message;
struct MessagingEndpoint;
}  // namespace extensions
namespace shuttle {
class ShuttleService;
class CeremonyObserver;
class NativePasskeyGateClient;

// Prototype only. The sole transport is a connected inherited AF_UNIX
// SOCK_SEQPACKET descriptor. No HTTP, MCP, CDP or JavaScript entry point.
// The launcher/broker and this browser must be outside the lane boundary.
class NativePasskeyController {
 public:
  NativePasskeyController(Profile* profile, ShuttleService* service);
  ~NativePasskeyController();
  static NativePasskeyController* ForContext(content::BrowserContext* context);
  void ExtensionTabCreated(const std::string& extension_id,
                           content::WebContents* source,
                           content::WebContents* created);
  void Opened(const extensions::ChannelEndpoint& source,
              const extensions::PortId& port,
              const extensions::MessagingEndpoint& sender,
              const std::string& target,
              extensions::mojom::ChannelType channel_type,
              const std::string& name);
  static bool Enabled();
  static bool Protected();
  void DispatchProtocolMessage(content::DevToolsAgentHost* host,
                               base::span<const uint8_t> message);
  void AgentHostClosed(content::DevToolsAgentHost* host);
  void Closed(const extensions::PortId& port);
  bool Observe(const extensions::ChannelEndpoint& source,
               const extensions::PortId& port,
               const extensions::Message& message);

 private:
  struct Channel {
    content::WeakDocumentPtr document;
    bool uso = false;
    std::string pending;
    uint64_t generation = 0;
    bool inventory_ui = false;
    bool account_setup = false;
    bool registration = false;
  };
  struct Request {
    content::WeakDocumentPtr document;
    content::WeakDocumentPtr notification;
    std::string agent, session, origin, rp_id, handle;
    base::ListValue candidates;
    base::TimeTicks expires;
    base::DictValue action;
    uint64_t candidate_generation = 0;
    std::string prompt_state = "waiting_for_configuration";
    base::TimeTicks permit_expires;
    bool permit = false;
    bool delivery_pending = false;
    bool signing_pending = false;
    base::TimeTicks signing_expires;
    bool supported = false;
    extensions::PortId request_port;
    bool consumed = false;
    bool cancelled = false;
    std::unique_ptr<CeremonyObserver> observer;
  };
  void Poll();
  base::DictValue Diagnostics() const;
  base::DictValue Verify(const base::DictValue& arguments);
  content::RenderFrameHost* VerificationFrame(const base::DictValue& arguments) const;
  bool verification_pending_ = false;
  uint64_t verification_generation_ = 0;
  base::TimeTicks verification_expires_;
  bool WorkerAlive() const;
  void Invalidate(int source_line = __builtin_LINE());
  void Reply(base::DictValue result);
  std::optional<extensions::WorkerId> worker_;
  std::unique_ptr<NativePasskeyGateClient> gate_client_;
  void ArmSigningGate();
  void GateCommand(int id, const std::string& method, base::DictValue params);
  bool SigningAuthorized();
  bool AuthorizedCaller(const base::DictValue& params) const;
  scoped_refptr<content::DevToolsAgentHost> gate_host_;
  bool gate_ready_ = false;
  bool gate_paused_ = false;
  bool gate_resumed_ = false;
  std::string gate_script_, gate_breakpoint_;
  int gate_line_ = -1, gate_column_ = -1, gate_end_column_ = -1;
  int caller_line_ = -1, caller_column_ = -1, caller_end_column_ = -1;
  bool invalid_ = false;
  int invalidation_site_ = 0;
  bool ceremony_started_ = false;
  bool preparation_request_blocked_ = false;
  content::WeakDocumentPtr armed_document_;
  std::string armed_agent_, armed_session_, armed_target_, armed_origin_;
  std::string setup_agent_, setup_session_;
  std::vector<base::WeakPtr<content::WebContents>> setup_tabs_;
  base::WeakPtr<content::WebContents> recovery_tab_;
  content::WeakDocumentPtr registration_document_, registration_prompt_;
  std::string registration_target_, registration_account_, registration_vault_;
  base::TimeTicks registration_expires_;
  bool registration_started_ = false, registration_saved_ = false, registration_completed_ = false;
  bool registration_default_vault_matches_ = false;
  std::string registration_ui_state_ = "not_started";
  bool RegistrationScope(content::RenderFrameHost* frame) const;
  bool PromptReplyScope(content::RenderFrameHost* frame) const;
  base::DictValue Registration(const base::DictValue& arguments);
  bool AccountSetupScope(content::RenderFrameHost* frame) const;
  bool HumanSetupTab(content::WebContents* tab) const;
  base::DictValue Account(const base::DictValue& arguments);
  base::DictValue Prepare(const base::DictValue& arguments);
  base::DictValue Arm(const base::DictValue& arguments);
  base::DictValue Toolbar(const base::DictValue& arguments);
  content::WeakDocumentPtr toolbar_menu_document_;
  std::string popup_focus_state_ = "unchecked";
  std::string popup_input_state_ = "not_started";
  bool popup_input_used_ = false;
  std::unique_ptr<NativePasskeyGateClient> action_client_;
  scoped_refptr<content::DevToolsAgentHost> action_host_;
  void Navigation(const std::string& target,
                  content::NavigationHandle* navigation);
  base::DictValue Approve(const base::DictValue& arguments);
  bool PinnedAdapter() const;
  void VerifyAdapter();
  bool adapter_verified_ = false;
  bool adapter_checked_ = false;
  bool adapter_verifying_ = false;
  base::FilePath verified_path_;
  base::DictValue Inspect(const base::DictValue& arguments);
  std::string Version() const;
  raw_ptr<Profile> profile_;
  raw_ptr<ShuttleService> service_;
  base::ScopedFD socket_;
  base::RepeatingTimer timer_;
  std::map<extensions::ChannelId, Channel> channels_;
  std::map<std::string, Request> requests_;
  base::WeakPtrFactory<NativePasskeyController> weak_factory_{this};
};
}  // namespace shuttle
#endif
