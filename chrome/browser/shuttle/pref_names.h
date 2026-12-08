// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_PREF_NAMES_H_
#define CHROME_BROWSER_SHUTTLE_PREF_NAMES_H_

namespace shuttle::prefs {

// Dictionary of agent profiles: id -> {"created": <base::Time as value>,
// optional "name", "color" (TabGroupColorId as int), "avatar" (URL),
// "audio" (muted/unmuted; missing inherits), kPersistSessionCookies}.
inline constexpr char kProfiles[] = "shuttle.profiles";

// Key in a kProfiles entry: false = the agent's session cookies end with the
// browser (missing = true: persisted and restored like the main partition's
// with "Continue where you left off").
inline constexpr char kPersistSessionCookies[] = "persist_session_cookies";

// Profile-local agent audio policy. Missing keys mean defaultMuted=true,
// muteAllAgents=false. Ordinary user tabs are outside this policy.
inline constexpr char kAudioSettings[] = "shuttle.audio";

// List of deleted profile ids whose storage still has to be removed from
// disk (the partition was loaded when the profile was deleted).
inline constexpr char kPendingDeletes[] = "shuttle.pending_deletes";

// Update check (UpdateChecker): the user setting (default on), the newest
// release version the last successful check found, its time, and the version
// whose chrome://agents banner the user dismissed.
inline constexpr char kUpdateCheckEnabled[] = "shuttle.update_check.enabled";
inline constexpr char kUpdateLatestVersion[] =
    "shuttle.update_check.latest_version";
inline constexpr char kUpdateLastCheck[] = "shuttle.update_check.last_check";
inline constexpr char kUpdateDismissedVersion[] =
    "shuttle.update_check.dismissed_version";

}  // namespace shuttle::prefs

#endif  // CHROME_BROWSER_SHUTTLE_PREF_NAMES_H_
