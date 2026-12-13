// SPDX-License-Identifier: MIT

// The ripper's choice of music (see music.h).

#include "rip/music.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ntdlib/commands/shape.h"
#include "ntdlib/ctr/snd/sar_options.h"
#include "ntdlib/nwsnd/commands.h"
#include "ntdlib/nwsnd/console.h"
#include "ntdlib/sar/formats.h"

namespace threesf::rip
{
namespace
{

// The label's words: the runs of ASCII letters and digits in it, in capitals. Unlike std::isalnum and std::toupper,
// this doesn't depend on the C locale.
std::vector<std::string> LabelWords(std::string_view label)
{
    std::vector<std::string> words;
    std::string word;
    for (char c : label)
    {
        if (c >= 'a' && c <= 'z')
        {
            c = static_cast<char>(c - 'a' + 'A');
        }

        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
        {
            word += c;
        }
        else if (!word.empty())
        {
            words.push_back(word);
            word.clear();
        }
    }

    if (!word.empty())
    {
        words.push_back(word);
    }

    return words;
}

// Whether `word` is `name`, or `name` and a number.
bool IsNumberedWord(std::string_view word, std::string_view name)
{
    if (!word.starts_with(name))
    {
        return false;
    }

    const std::string_view rest = word.substr(name.size());
    return std::all_of(rest.begin(), rest.end(), [](char c) { return c >= '0' && c <= '9'; });
}

// The shape of a sequence sound's commands (ntdlib::nwsnd::WalkSequence), or nothing when the sequence doesn't parse.
std::optional<ntdlib::commands::SequenceShape> ShapeOf(const ntdlib::sar::SoundArchive& archive,
                                                       const ntdlib::sar::SoundInfo& sound)
{
    try
    {
        const ntdlib::sar::Sequence sequence =
            ntdlib::sar::Sequence::Parse(archive.FileData(sound.file_id), ntdlib::ctr::kSarOptions);
        return ntdlib::nwsnd::WalkSequence(sequence.data, sound.start_offset,
                                           ntdlib::nwsnd::GrammarOf<ntdlib::nwsnd::CtrPolicy>());
    }
    catch (const std::exception&)
    {
        return std::nullopt;
    }
}

} // namespace

bool LabelMarksMusic(std::string_view label)
{
    const std::vector<std::string> words = LabelWords(label);
    if (words.size() >= 2 && words[0] == "SEQ" && words[1] == "M")
    {
        return true;
    }

    for (const std::string& word : words)
    {
        if (word.starts_with("BGM") || IsNumberedWord(word, "JIN") || IsNumberedWord(word, "JINGLE") ||
            IsNumberedWord(word, "JNG") || IsNumberedWord(word, "JG") || IsNumberedWord(word, "FANFARE"))
        {
            return true;
        }
    }

    return false;
}

bool IsMusic(const ntdlib::sar::SoundArchive& archive, const ntdlib::sar::SoundInfo& sound)
{
    if (LabelMarksMusic(sound.name))
    {
        return true;
    }

    if (sound.type != ntdlib::sar::SoundType::kSequence)
    {
        return false;
    }

    // A sequence that doesn't parse isn't music here; ripping it reports the problem.
    const std::optional<ntdlib::commands::SequenceShape> shape = ShapeOf(archive, sound);
    return shape && ntdlib::commands::PlaysLikeMusic(*shape);
}

bool SendsToBusA(const ntdlib::sar::SoundArchive& archive, const ntdlib::sar::SoundInfo& sound)
{
    if (sound.type != ntdlib::sar::SoundType::kSequence)
    {
        return false;
    }

    const std::optional<ntdlib::commands::SequenceShape> shape = ShapeOf(archive, sound);
    return shape && shape->aux_sends[0];
}

} // namespace threesf::rip
