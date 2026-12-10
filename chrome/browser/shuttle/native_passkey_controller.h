// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license in LICENSE.
#ifndef CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_
#define CHROME_BROWSER_SHUTTLE_NATIVE_PASSKEY_CONTROLLER_H_

#include <map>
#include <string>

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
  };
  struct Request {
    content::WeakDocumentPtr document;
    content::WeakDocumentPtr notification;
    std::string agent, session, origin, rp_id, handle;
    base::ListValue candidates;
    base::TimeTicks expires;
    base::DictValue action;
    uint64_t candidate_generation = 0;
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
  bool WorkerAlive() const;
  void Invalidate();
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
  bool ceremony_started_ = false;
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
