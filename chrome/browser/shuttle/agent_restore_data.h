// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_AGENT_RESTORE_DATA_H_
#define CHROME_BROWSER_SHUTTLE_AGENT_RESTORE_DATA_H_

namespace shuttle {

// Persisted in the session service's per-tab extra data. Identity is
// independent of tab group and browser window lifetimes. The creation time
// distinguishes a deleted identity from a later agent created with the same
// human-chosen id.
inline constexpr char kRestoreAgent[] = "shuttle.agent";
inline constexpr char kRestoreAgentCreated[] = "shuttle.agent-created";
inline constexpr char kRestoreSession[] = "shuttle.session";
inline constexpr char kRestoreViewportWidth[] = "shuttle.viewport-width";
inline constexpr char kRestoreViewportHeight[] = "shuttle.viewport-height";
inline constexpr char kRestoreViewportScale[] = "shuttle.viewport-scale";
inline constexpr char kRestoreViewportDeviceScale[] =
    "shuttle.viewport-device-scale";
inline constexpr char kRestoreViewportMobile[] = "shuttle.viewport-mobile";

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_AGENT_RESTORE_DATA_H_
