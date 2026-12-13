// SPDX-License-Identifier: MIT

// The ripper's choice of music for 3sfrip's --bgm: by a sound's label, or by the shape of its sequence (ntdlib's
// commands/shape.h). The walk that finds a sequence's shape also finds the aux buses that it sends to.

#pragma once

#include <cstdint>
#include <string_view>

#include "ntdlib/sar/formats.h"

namespace threesf::rip
{

// Whether a sound's label marks it as music: its first two words (the runs of ASCII letters and digits in it, in any
// case) are SEQ and M, or one of its words starts with BGM, or is JIN, JINGLE, JNG, JG or FANFARE with or without a
// number.
bool LabelMarksMusic(std::string_view label);

// Whether a sound is music, as 3sfrip's --bgm picks: its label marks it as music, or it's a sequence that plays like
// music (ntdlib::commands::PlaysLikeMusic: 3 tracks or more and 50 notes or more). The second rule finds the music that
// a label doesn't mark, and the music in archives without labels.
bool IsMusic(const ntdlib::sar::SoundArchive& archive, const ntdlib::sar::SoundInfo& sound);

// Whether a sound is a sequence whose commands send to aux bus A (ntdlib::commands::SequenceShape::aux_sends). A
// sequence that doesn't parse doesn't.
bool SendsToBusA(const ntdlib::sar::SoundArchive& archive, const ntdlib::sar::SoundInfo& sound);

} // namespace threesf::rip
