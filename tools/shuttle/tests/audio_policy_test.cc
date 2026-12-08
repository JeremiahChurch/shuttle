// Copyright 2026 Silkweave
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "chrome/browser/shuttle/audio_policy.h"

#include <initializer_list>

// Compile with a C++20 or newer compiler and -fsyntax-only. These assertions
// exercise the production resolver, including both values of the default and
// master mute, overrides, and corrupt stored preferences.
namespace shuttle {

constexpr bool CheckAudioPolicy() {
  for (bool default_muted : {false, true}) {
    if (ResolveAudioMuted(false, default_muted, "default") != default_muted ||
        ResolveAudioMuted(false, default_muted, "invalid") != default_muted ||
        !ResolveAudioMuted(false, default_muted, "muted") ||
        ResolveAudioMuted(false, default_muted, "unmuted")) {
      return false;
    }
    for (auto mode : {"default", "muted", "unmuted", "invalid"}) {
      if (!ResolveAudioMuted(true, default_muted, mode)) {
        return false;
      }
    }
  }
  return true;
}

static_assert(CheckAudioPolicy());
static_assert(IsValidAudioMode("default"));
static_assert(IsValidAudioMode("muted"));
static_assert(IsValidAudioMode("unmuted"));
static_assert(!IsValidAudioMode(""));
static_assert(!IsValidAudioMode("false"));
static_assert(!IsValidAudioMode("Unmuted"));

}  // namespace shuttle
