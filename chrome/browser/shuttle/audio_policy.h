// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef CHROME_BROWSER_SHUTTLE_AUDIO_POLICY_H_
#define CHROME_BROWSER_SHUTTLE_AUDIO_POLICY_H_

#include <string_view>

namespace shuttle {

constexpr bool IsValidAudioMode(std::string_view mode) {
  return mode == "default" || mode == "muted" || mode == "unmuted";
}

// A master mute wins over exceptions. Unknown stored modes inherit the default.
constexpr bool ResolveAudioMuted(bool mute_all_agents,
                                 bool default_muted,
                                 std::string_view mode) {
  return mute_all_agents || mode == "muted" ||
         (mode != "unmuted" && default_muted);
}

}  // namespace shuttle

#endif  // CHROME_BROWSER_SHUTTLE_AUDIO_POLICY_H_
