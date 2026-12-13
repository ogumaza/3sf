// SPDX-License-Identifier: MIT

// 3sfrip's jobs (see rip_jobs.h).

#include "cli/rip_jobs.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ntdlib/ctr/snd/game_effects.h"
#include "ntdlib/ctr/snd/sar_options.h"
#include "ntdlib/ctr/snd/starting_tracks.h"
#include "ntdlib/rip/archive.h"
#include "ntdlib/rip/skip.h"
#include "ntdlib/sar/formats.h"
#include "ntdlib/sound_pieces.h"
#include "xsflib/cli/length_analysis.h"
#include "xsflib/cli/rip.h"

#include "rip/length.h"
#include "rip/music.h"
#include "rip/rip.h"
#include "threesf/format.h"

namespace threesf::cli
{

using ntdlib::ctr::kSarOptions;

std::vector<uint32_t> SoundsOf(const std::vector<Job>& jobs)
{
    std::vector<uint32_t> sounds;
    for (const Job& job : jobs)
    {
        const std::vector<uint32_t> played = job.Sounds();
        sounds.insert(sounds.end(), played.begin(), played.end());
    }

    return sounds;
}

SequenceStart StartOf(const ntdlib::sar::SoundArchive& archive, std::string_view archive_sha1, uint32_t sound)
{
    if (archive_sha1.empty())
    {
        return {};
    }

    const std::string& label = archive.Sounds()[sound].name;
    SequenceStart start = ntdlib::ctr::snd::StartingSequenceTracks(archive_sha1, label);
    start.game_effect =
        ntdlib::ctr::snd::GameEffectOf(ntdlib::ctr::snd::FindArchiveEffects(archive_sha1), label, start.game_effect);

    return start;
}

SequenceStart StartOf(const Job& job, const ntdlib::sar::SoundArchive& archive, std::string_view archive_sha1,
                      uint32_t sound)
{
    return job.start ? *job.start : StartOf(archive, archive_sha1, sound);
}

void AnalyzeLengths(std::vector<Job>& jobs, const ntdlib::sar::SoundArchive& archive, const ArchiveData& data,
                    const std::vector<uint8_t>& firmware, const Variables& variables, unsigned threads)
{
    struct Measure
    {
        uint32_t index;
        bool sequence;
        std::string label; // for the warning of a failed analysis
        SequenceStart start;
        uint32_t effect_set;
        xsflib::rip::Limit limit;
        std::optional<rip::Timing> timing;
    };

    // Music runs to the long limit. Sound effects keep the default limit.
    const auto limit = [&archive](const Job&, uint32_t sound)
    {
        return rip::IsMusic(archive, archive.Sounds()[sound]) ? xsflib::rip::Limit::kLong
                                                              : xsflib::rip::Limit::kDefault;
    };
    const auto make_measure =
        [&archive, &data](const Job& job, uint32_t sound, const std::string& label, xsflib::rip::Limit sound_limit)
    {
        const SequenceStart start = StartOf(job, archive, data.archive_sha1, sound);
        return Measure{sound, job.sequence, label, start, data.EffectSet(start), sound_limit, std::nullopt};
    };

    const rip::LengthAnalyzer analyzer(data.archive, firmware, variables, data.groups, data.effects);
    const auto analyze = [&analyzer, &data](Measure& measure)
    {
        if (!measure.sequence)
        {
            return false;
        }

        measure.timing =
            analyzer.Analyze(measure.index, measure.start, &data.EffectsOf(measure.effect_set), measure.limit);

        return true;
    };
    ntdlib::MeasurePieces(jobs, archive, threads, limit, make_measure, analyze);
}

std::size_t AnalyzeAndDropSilent(std::vector<Job>& jobs, const ntdlib::sar::SoundArchive& archive,
                                 const ArchiveData& data, const std::vector<uint8_t>& firmware,
                                 const Variables& variables, const Options& o)
{
    const auto sounds_of = [](const Job& job)
    {
        return job.Sounds();
    };
    std::size_t silent = ntdlib::rip::SkipMuted(jobs, archive, sounds_of);
    if (o.lengths && !jobs.empty())
    {
        AnalyzeLengths(jobs, archive, data, firmware, variables, o.jobs);
        silent += xsflib::cli::SkipSilent(jobs);
    }

    return silent;
}

bool PicksSounds(const Options& o)
{
    return o.bgm || !o.only_text.empty();
}

std::vector<Job> SelectSounds(const ntdlib::sar::SoundArchive& archive, const Options& o, bool with_wave_sounds)
{
    std::vector<Job> jobs;
    const auto& sounds = archive.Sounds();
    for (std::size_t i = 0; i < sounds.size(); i++)
    {
        const auto& s = sounds[i];
        const bool sequence = s.type == ntdlib::sar::SoundType::kSequence;
        if (!sequence && !(with_wave_sounds && s.type == ntdlib::sar::SoundType::kWaveSound))
        {
            continue; // streams are out of scope
        }

        if (std::regex_search(s.name, o.only) && (!o.bgm || rip::IsMusic(archive, s)))
        {
            jobs.push_back({static_cast<uint32_t>(i), s.name, sequence, std::nullopt, {}});
        }
    }

    return jobs;
}

std::vector<Job> SelectArchiveSounds(const ntdlib::sar::SoundArchive& archive, const Options& o)
{
    const auto is_music = [&archive](uint32_t sound)
    {
        return rip::IsMusic(archive, archive.Sounds()[sound]);
    };
    const auto make_job = [](uint32_t index, const std::string& label, std::vector<uint32_t> sounds)
    {
        return Job{index, label, true, std::nullopt, std::move(sounds)};
    };

    return ntdlib::SelectPieceSounds(archive, rip::FindPieces(archive), o.only, o.bgm, is_music, make_job);
}

void AddArrangements(std::vector<Job>& jobs, const ntdlib::sar::SoundArchive& archive, std::string_view archive_sha1)
{
    std::vector<Job> all;
    for (Job& job : jobs)
    {
        const bool alone = job.sounds.size() <= 1;
        const std::string name = archive.Sounds()[job.index].name;
        all.push_back(std::move(job));
        if (!alone)
        {
            continue;
        }

        const Job piece = all.back();
        for (const auto& arrangement : ntdlib::ctr::snd::SequenceArrangements(archive_sha1, name))
        {
            Job state = piece;
            state.label += arrangement.suffix;
            state.start = arrangement.start;
            all.push_back(std::move(state));
        }

        const std::vector<uint32_t>& banks = archive.Sounds()[piece.index].banks;
        if (banks.empty())
        {
            continue;
        }

        for (const auto& arrangement : ntdlib::ctr::snd::BankArrangements(archive_sha1, banks.front()))
        {
            Job state = piece;
            state.label += arrangement.suffix;
            state.start = StartOf(archive, archive_sha1, piece.index);
            state.start->banks = arrangement.start.banks;
            all.push_back(std::move(state));
        }
    }

    jobs = std::move(all);
}

std::vector<uint32_t> SoundIds(const Job& job)
{
    std::vector<uint32_t> ids;
    for (const uint32_t sound : job.Sounds())
    {
        ids.push_back(ntdlib::sar::ItemId(ntdlib::sar::kSoundItem, sound));
    }

    return ids;
}

std::string SoundLabels(const ntdlib::sar::SoundArchive& archive, const Job& job)
{
    std::string labels;
    for (const uint32_t sound : job.Sounds())
    {
        labels += (labels.empty() ? "" : ", ") + archive.Sounds()[sound].name;
    }

    return labels;
}

uint32_t SoundId(const Job& job)
{
    return ntdlib::sar::ItemId(ntdlib::sar::kSoundItem, job.index);
}

} // namespace threesf::cli
