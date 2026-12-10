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
#include "extensions/common/api/messaging/port_id.h"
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
  void Closed(const extensions::PortId& port);
  bool Observe(const extensions::ChannelEndpoint& source,
               const extensions::PortId& port,
               const extensions::Message& message);

 private:
  struct Channel {
    content::WeakDocumentPtr document;
    bool notification = false;
    bool inventory_ui = false;
    bool inventory_pending = false;
    base::TimeTicks inventory_expires{};
  };
  struct Request {
    content::WeakDocumentPtr document;
    content::WeakDocumentPtr notification;
    std::string agent, session, origin, rp_id, handle;
    extensions::PortId prompt_port;
    base::ListValue candidates;
    base::TimeTicks expires;
    bool stock_gate_unavailable = false;
    bool supported = false;
    bool locked = false;
    bool ambiguous = false;
    extensions::PortId request_port;
    bool consumed = false;
    bool cancelled = false;
    std::unique_ptr<CeremonyObserver> observer;
  };
  void Poll();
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
