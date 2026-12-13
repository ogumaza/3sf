// SPDX-License-Identifier: MIT

// 3sfrip: builds 3SF sets (.3sflib + .mini3sf files) from 3DS games and sound archives.
//
// usage: 3sfrip [options] <input> [<input> ...]
//   <input>          a decrypted ROM image (.3ds/.cci, .cxi or .cia; encrypted images are rejected), an extracted game
//                    directory (exefs/code.bin, exefs/exheader.bin and romfs/), or a sound archive (.bcsar). A DSP
//                    firmware file among the inputs isn't ripped: the sound archives among them use it.
//   -o, --output DIR the directory the rips go in (default: one next to each input, named after it with "_3sf" added)
//   --list           list the sound archives and the game's program ID, then stop
//   --mode game|archive
//                    game mode runs the game's sound code and requires a driver profile for the game
//                    (src/rip/rip.cpp). It's the default when there's one. Archive mode plays a sound archive with
//                    3SF's model of the SDK sound player instead.
//   --firmware FILE  the DSP firmware for archive mode: any 3DS game's dspaudio.cdc, or the dspfirm.cdc that homebrew
//                    dumps from a console. By default, a .bcsar uses a firmware file given along with it or else one
//                    in the archive's directory, and a game uses the firmware the game has.
//   --archive PATH   archive mode on a game: rip only this sound archive (RomFS path)
//   --only REGEX     rip only sounds whose label matches (ECMAScript regex)
//   --bgm            rip only the music (rip::IsMusic), and with --only, only the music whose label matches
//   --no-length      don't analyze lengths (no length/fade tags, and only the sounds at a volume of 0 are found to make
//                    no sound)
//   --var N=V        archive mode: set variable N (0 to 15 the player's, 16 to 31 the global ones) to V before each
//                    sequence starts, and write it in the 3sf_var tag; repeat it for more variables
//   --jobs N         length analyses run in parallel (default: the number of CPU threads, at most 8 in a 32-bit build)
//   -q, --quiet      print errors and warnings only
//   --game NAME      game tag (default: the name of the image, directory or archive)
//   --artist NAME, --year YEAR, --copyright TEXT, --by NAME (3sfby)
//   --version        print the version
//
// A sound archive can keep groups of its files outside it, in group files (.bcgrp) that the game loads itself. Archive
// mode finds them by their names in a game's RomFS, or in a loose archive's folder and the folders below it. A rip
// keeps the copies in them that its sequences play. A piece of music whose channels the game plays as separate
// sequences makes one .mini3sf. It starts them together (docs/3sf.md, "Sounds that play together").
//
// Sequences whose data isn't all in the archive and its group files are listed and skipped, and so are the sounds that
// make no sound: those whose volume in the archive is 0, and the sequences that the length analysis finds never sound.
// The inputs are ripped one after another, and one that fails doesn't stop the rest. Dropping files on the program
// gives it the files as inputs. --list prints to stdout, through the copy of stdout that BeforeInputs takes before it
// silences Teakra there. The progress lines go to xsflib's progress stream, which --quiet silences.
//
// Some games' code changes a sequence as it starts. It quiets tracks or sets variables, the tempo, the pitch, the banks
// or the sends. Archive mode finds those games by the SHA-1 of the sound archive and the sounds by their labels
// (ntdlib::ctr::snd::StartingSequenceTracks). It writes the start in the mini's tags (WriteSequenceStart), and the
// length analysis plays the sequence so.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ntdlib/ctr/dsp/quiet_stdout.h"
#include "ntdlib/ctr/snd/game_effects.h"
#include "ntdlib/ctr/snd/sar_options.h"
#include "ntdlib/ctr/snd/starting_tracks.h"
#include "ntdlib/rip/archive.h"
#include "ntdlib/rip/archive_mode.h"
#include "ntdlib/rip/skip.h"
#include "ntdlib/sar/formats.h"
#include "xsflib/cli/rip.h"
#include "xsflib/rip/length_tags.h"
#include "xsflib/rip/tool.h"
#include "xsflib/sha1.h"
#include "xsflib/text.h"

#include "cli/firmware_inputs.h"
#include "cli/rip_jobs.h"
#include "nnsnd/aux_effects.h"
#include "rip/effects.h"
#include "rip/game.h"
#include "rip/length.h"
#include "rip/music.h"
#include "rip/rip.h"
#include "threesf/format.h"

using namespace threesf;
using namespace threesf::cli;
namespace fs = std::filesystem;

namespace
{

using ntdlib::ctr::kSarOptions;
using ntdlib::ctr::snd::ArchiveEffects;
using ntdlib::ctr::snd::FindArchiveEffects;
using ntdlib::ctr::snd::FindGameEffects;
using ntdlib::ctr::snd::FindGameEffectsOfArchive;
using ntdlib::ctr::snd::FindOtherBuild;
using ntdlib::ctr::snd::GameEffects;
using ntdlib::ctr::snd::SequenceEffect;
using ntdlib::rip::RippedArchive;
using xsflib::cli::Output;
using xsflib::cli::Progress;
using xsflib::rip::InputPath;
using xsflib::rip::NameOfInput;

// The extension of a mini without its dot, for the last lines of a rip (xsflib::cli::RipSummary).
constexpr char kMiniWord[] = "mini3sf";

// What a sound archive holds, for --list (ntdlib::rip::DescribeArchive).
std::string DescribeArchive(std::vector<uint8_t> bytes)
{
    return ntdlib::rip::DescribeArchive(std::move(bytes), kSarOptions);
}

// The skipped sounds of a rip, for its last line: those whose data is missing, then those that make no sound.
std::string SkippedText(std::size_t missing_data, std::size_t silent)
{
    return xsflib::cli::SkippedText({{missing_data, xsflib::cli::kDataMissing}, {silent, xsflib::cli::kNoSound}},
                                    "sound");
}

// The banks that the starts of `jobs` give their sequences (StartOf, by the archive's SHA-1 `archive_sha1`). A library
// keeps their files too (ntdlib::rip::KeepLibraryFiles).
std::vector<uint32_t> StartBanks(const ntdlib::sar::SoundArchive& archive, const std::vector<Job>& jobs,
                                 std::string_view archive_sha1)
{
    std::vector<uint32_t> start_banks;
    for (const Job& job : jobs)
    {
        for (const uint32_t sound : job.Sounds())
        {
            if (const SequenceStart start = StartOf(job, archive, archive_sha1, sound); start.banks)
            {
                start_banks.insert(start_banks.end(), start.banks->begin(), start.banks->end());
            }
        }
    }

    return start_banks;
}

// Loads the sound archive `archive_file` and adds the group files `groups` to it. Returns nothing after an error
// message if either can't be read. A truncated archive gets a warning.
std::optional<ntdlib::sar::SoundArchive> LoadArchive(const rip::FileChunk& archive_file,
                                                     const std::vector<rip::FileChunk>& groups)
{
    std::optional<ntdlib::sar::SoundArchive> archive =
        ntdlib::rip::LoadArchiveToRip(archive_file.data, archive_file.path, kSarOptions);
    if (!archive)
    {
        return std::nullopt;
    }

    for (const rip::FileChunk& group : groups)
    {
        try
        {
            archive->AddGroupFile(group.data);
        }
        catch (const std::exception& e)
        {
            std::fprintf(stderr, "error: %s: %s\n", group.path.c_str(), e.what());
            return std::nullopt;
        }
    }

    return archive;
}

// The entry of a known archive, found by its SHA-1 `sha1`, or nothing. A known archive has its game's effects. They
// take the place of those of the game that holds the archive. Another build of a known archive gets a note. The tables
// of effects don't hold its settings.
const ArchiveEffects* FindKnownArchive(const ntdlib::sar::SoundArchive& archive, const std::string& archive_path,
                                       const std::string& sha1)
{
    const ArchiveEffects* known = FindArchiveEffects(sha1);
    if (known)
    {
        std::fprintf(Progress(), "aux effects of %s: %s\n", known->game, rip::DescribeEffects(known->buses).c_str());
    }
    else if (const ArchiveEffects* other = FindOtherBuild(archive, sha1))
    {
        std::fprintf(stderr,
                     "note: %s looks like the sound archive of %s, but not the build that 3sfrip knows (%s); its rips "
                     "play without that game's effects\n",
                     archive_path.c_str(), other->game, other->build);
        if (ntdlib::ctr::snd::HasSequenceStarts(ntdlib::ctr::snd::ArchiveSha1Of(*other)))
        {
            std::fputs("note: a sequence that 3sfrip has no start for in this build plays every track\n", stderr);
        }
    }

    return known;
}

// What an archive's library declares in its descriptor: the version, whether minis start sequences in later frames, and
// the effect sets.
struct DescriptorChoice
{
    uint32_t version = ArchiveDescriptor::kVersion;
    bool timed_starts = false;
    std::vector<nnsnd::AuxEffectLists> effect_sets;
};

// A set whose minis play several sounds gets version 2 of the archive descriptor. Players of 3SF 1.3.3 and older refuse
// it. A set whose minis change a variable in a later frame, set a track variable, set the random generator, set a tempo
// ratio, pitch or low-pass, give a sequence other banks, give sends or set tracks' volumes gets flag bit 4
// (NeedsTimedStarts). Players of 3SF 1.4 refuse it. A set with a sequence that the game plays with an effect for some
// sequences alone gets the game's effects as effect sets, in version 3 (docs/3sf.md, "Effect sets").
DescriptorChoice ChooseDescriptor(const std::vector<Job>& jobs, const ntdlib::sar::SoundArchive& archive,
                                  const ArchiveData& data)
{
    DescriptorChoice choice;
    bool sets = false;
    for (const Job& job : jobs)
    {
        if (job.sounds.size() > 1)
        {
            choice.version = ArchiveDescriptor::kListVersion;
        }

        for (const uint32_t sound : job.Sounds())
        {
            const SequenceStart start = StartOf(job, archive, data.archive_sha1, sound);
            choice.timed_starts = choice.timed_starts || NeedsTimedStarts(start);
            sets = sets || data.EffectSet(start) != 0;
        }
    }

    if (sets)
    {
        for (const SequenceEffect& game_effect : data.known->game_effects)
        {
            choice.effect_sets.push_back(game_effect.buses);
        }
    }

    return choice;
}

// The mini of `job` in archive mode, with `tags` and the library `lib_name`. The 3sf_sound tag of a piece lists the
// labels of its sequences. The tag of a later state contains the sequence's label, without the state's suffix. The
// 3sf_mute and 3sf_silence tags apply to every sequence of a piece, and so does the 3sf_aux tag of the effect set. A
// piece whose sequences start in different ways gets none of them.
std::vector<uint8_t> BuildJobMini(const Job& job, Tags tags, const ntdlib::sar::SoundArchive& archive,
                                  const ArchiveData& data, const std::string& archive_path, const std::string& lib_name)
{
    if (job.sounds.size() > 1 || job.start)
    {
        tags["3sf_sound"] = SoundLabels(archive, job);
    }

    const std::vector<uint32_t> sounds = job.Sounds();
    const SequenceStart start = StartOf(job, archive, data.archive_sha1, sounds.front());
    const auto same = [&](uint32_t sound)
    {
        return StartOf(job, archive, data.archive_sha1, sound) == start;
    };
    if (std::all_of(sounds.begin(), sounds.end(), same))
    {
        WriteSequenceStart(start, tags);
        if (const uint32_t set = data.EffectSet(start); set != 0)
        {
            tags["3sf_aux"] = std::to_string(set);
        }
    }
    else
    {
        std::fprintf(stderr,
                     "warning: %s: the sequences of %s start in different ways; its mini starts each of them as the "
                     "archive does\n",
                     archive_path.c_str(), job.label.c_str());
    }

    return rip::BuildArchiveMini(SoundIds(job), lib_name, std::move(tags));
}

// What the archives of one input's rip in archive mode share: the output folder, the file names that the rip has taken,
// the options, the game's name for the tags, and the number of sounds that --only has picked so far.
struct ArchiveRip
{
    const fs::path& out_dir;
    rip::FileNames& names;
    const Options& o;
    std::string game_name;
    std::size_t matched = 0;
};

// Rips one sound archive in archive mode, with the group files `groups` that the game keeps beside it, the DSP firmware
// `firmware`, under the name that the library gives it, and the game's `effects` on the aux buses. The library takes
// the name `lib_base`. Returns the number of .mini3sf files written, or -1 on an error, the text of the skipped sounds,
// and whether to report the archive: not when --only or --bgm picked none of its sounds. The caller prints the last
// line of the rip.
//
// This function, RipLooseArchive and RipGameInArchiveMode are 3sfrip's frame of archive mode. ntdlib's frame for the
// FSAR rip tools (ntdlib/rip/archive_mode.h) does the same steps in its RipArchive, RipLooseArchive and RipArchives.
// 3sfrip keeps its frame for jobs of several sounds, the starts of known games and the firmware. A change to a step
// of one frame goes into the other.
RippedArchive RipArchive(ArchiveRip& input_rip, const std::string& lib_base, const rip::FileChunk& archive_file,
                         const std::vector<rip::FileChunk>& groups, const FirmwareFile& firmware,
                         const nnsnd::AuxEffectLists& effects)
{
    const Options& o = input_rip.o;
    const std::string& archive_path = archive_file.path;
    const std::optional<ntdlib::sar::SoundArchive> archive = LoadArchive(archive_file, groups);
    if (!archive)
    {
        return {-1, ""};
    }

    std::vector<Job> jobs = SelectArchiveSounds(*archive, o);
    input_rip.matched += jobs.size();
    if (jobs.empty())
    {
        // An archive without sequences has nothing to rip. One in which --only or --bgm picked nothing isn't reported.
        return {.picked = !PicksSounds(o)};
    }

    const auto sounds_of = [](const Job& job)
    {
        return job.Sounds();
    };
    const auto missing = [&archive](uint32_t sound)
    {
        return ntdlib::rip::MissingData(*archive, sound, kSarOptions);
    };
    const std::size_t skipped = ntdlib::rip::SkipIncomplete(jobs, *archive, sounds_of, missing);
    const std::string sha1 = xsflib::Sha1::Hex(xsflib::Sha1::Of(archive_file.data));
    AddArrangements(jobs, *archive, sha1);

    const ArchiveEffects* known = FindKnownArchive(*archive, archive_path, sha1);
    const nnsnd::AuxEffectLists& buses = known ? known->buses : effects;
    const ArchiveData data = {archive_file.data, archive->GroupFiles(), buses, sha1, known};
    const std::size_t silent = AnalyzeAndDropSilent(jobs, *archive, data, firmware.bytes, o.variables, o);
    const std::string skipped_text = SkippedText(skipped, silent);
    if (jobs.empty())
    {
        return {0, skipped_text};
    }

    const DescriptorChoice descriptor = ChooseDescriptor(jobs, *archive, data);

    // Archive mode's model reads only the files that the sequences play, with the banks that their starts give them.
    // Without a cut, the library contains the whole archive and every group file.
    const std::optional<ntdlib::rip::LibraryFiles<rip::FileChunk>> kept = ntdlib::rip::KeepLibraryFiles(
        *archive, archive_path, groups, SoundsOf(jobs), StartBanks(*archive, jobs, sha1), true);
    const std::vector<uint8_t>& library_archive = kept ? kept->archive : archive_file.data;
    const std::vector<rip::FileChunk>& library_groups = kept ? kept->groups : groups;
    const Tags common = xsflib::cli::RipTags(o, input_rip.game_name, "3sf", "archive");
    const auto lib =
        rip::BuildArchiveLibrary(archive_path, library_archive, firmware.path, firmware.bytes, common, library_groups,
                                 descriptor.version, buses, descriptor.timed_starts, descriptor.effect_sets);
    const std::optional<std::string> written =
        xsflib::cli::WriteLibrary(input_rip.out_dir, input_rip.names, lib_base, lib);
    if (!written)
    {
        return {-1, skipped_text};
    }

    const std::string& lib_name = *written;

    Tags mini_tags = common;
    if (!o.variables.empty())
    {
        mini_tags["3sf_var"] = FormatVariables(o.variables);
    }

    const auto build_mini = [&](const Job& job, Tags tags)
    {
        return BuildJobMini(job, std::move(tags), *archive, data, archive_path, lib_name);
    };
    const int count = xsflib::cli::WriteMinis(input_rip.out_dir, input_rip.names, jobs, mini_tags,
                                              xsflib::rip::LengthFrom::kFirstSound, "3sf_sound", build_mini);

    return {count, skipped_text};
}

// The file name that a rip gives the DSP firmware in its library. A firmware file from the game's RomFS keeps its path
// there instead.
constexpr char kFirmwareName[] = "dspaudio.cdc";

constexpr char kArchiveModeNotice[] =
    "note: in archive mode, 3SF's model of the SDK sound player plays the sounds instead of the\n"
    "      game's code, and the DSP still runs real firmware. For exact rips of a game with a\n"
    "      driver profile, give 3sfrip the decrypted game\n";

// The game tag: the value of --game, or else the name of the input.
std::string GameName(const Options& o, const std::string& input)
{
    return o.game_name.empty() ? NameOfInput(input) : o.game_name;
}

// The effects that the game `found` puts on the aux buses, with a line that names them, or none for a null `found`.
nnsnd::AuxEffectLists EffectsOfGame(const GameEffects* found)
{
    if (!found)
    {
        return {};
    }

    std::fprintf(Progress(), "aux effects of %s: %s\n", found->game, rip::DescribeEffects(found->buses).c_str());

    return found->buses;
}

// Rips a loose sound archive in archive mode. Returns the exit code.
int RipLooseArchive(const std::string& input, const fs::path& out_dir, const Options& o, rip::FileNames& names)
{
    const std::string file_name = InputPath(input).filename().string();
    if (const int refused = xsflib::cli::RefuseLooseArchiveOptions(input, o))
    {
        return refused;
    }

    rip::FileChunk archive_file{file_name, {}};
    if (!ReadWholeFile(input, archive_file.data))
    {
        std::fprintf(stderr, "error: %s: can't read it\n", input.c_str());
        return 1;
    }

    std::optional<FirmwareFile> firmware = LooseArchiveFirmware(input, o);

    // Listing doesn't require the firmware. It names the firmware that a rip would use.
    if (o.list)
    {
        std::fprintf(Output(), "%s: a sound archive, %s\n", input.c_str(), DescribeArchive(archive_file.data).c_str());
        std::fprintf(Output(), "firmware: %s\n",
                     firmware ? firmware->path.c_str() : "none found, so ripping requires --firmware");
        return 0;
    }

    if (!firmware)
    {
        std::fprintf(stderr,
                     "error: %s: a sound archive doesn't hold the DSP firmware that plays it. Give a firmware\n"
                     "       file along with the archive (or with --firmware), or put one in the archive's folder:\n"
                     "       any 3DS game's dspaudio.cdc, or the dspfirm.cdc that homebrew dumps from a console.\n"
                     "       The rip keeps a copy of it\n",
                     file_name.c_str());
        return 1;
    }

    std::fprintf(Progress(), "firmware: %s\n", firmware->path.c_str());

    // The library names the firmware of a loose archive kFirmwareName, whatever its file is called.
    firmware->path = kFirmwareName;

    // The group files in the archive's folder and the folders below it, and in the SARC archives in its folder.
    const std::vector<rip::FileChunk> groups =
        ntdlib::rip::GroupsInFolder<rip::FileChunk>(archive_file.data, InputPath(input).parent_path(), kSarOptions);

    std::fprintf(stderr, "%s", kArchiveModeNotice);

    // A loose archive comes with no program ID. A game of the table by program ID that lists the archive's SHA-1 gives
    // its effects (FindGameEffectsOfArchive).
    const nnsnd::AuxEffectLists effects =
        EffectsOfGame(FindGameEffectsOfArchive(xsflib::Sha1::Hex(xsflib::Sha1::Of(archive_file.data))));

    ArchiveRip input_rip{out_dir, names, o, GameName(o, input)};
    const RippedArchive ripped = RipArchive(input_rip, input_rip.game_name, archive_file, groups, *firmware, effects);
    if (ripped.minis < 0)
    {
        return 1;
    }

    if (input_rip.matched == 0 && PicksSounds(o))
    {
        return xsflib::rip::NoSoundMatches(o.only_text, o.bgm);
    }

    xsflib::cli::ReportRip(input, out_dir, static_cast<std::size_t>(ripped.minis), kMiniWord, ripped.skipped);

    return 0;
}

// The DSP firmware that archive mode plays a game's archives with: the file that --firmware names, or else the game's
// firmware (rip::FindGameFirmware). A rip names the firmware by its RomFS path, or else kFirmwareName. Returns nothing
// after an error message if there's none.
std::optional<FirmwareFile> ChooseGameFirmware(const rip::GameFiles& game, const rip::GameProfile* profile,
                                               const Options& o)
{
    FirmwareFile firmware{kFirmwareName, o.firmware.bytes};
    if (firmware.bytes.empty())
    {
        if (auto found = rip::FindGameFirmware(game, profile))
        {
            std::fprintf(Progress(), "firmware: %s\n", FirmwareSource(*found).c_str());
            if (!found->romfs_path.empty())
            {
                firmware.path = found->romfs_path;
            }

            firmware.bytes = std::move(found->data);
        }
    }

    if (firmware.bytes.empty())
    {
        std::fprintf(stderr,
                     "error: no DSP firmware (a DSP1 image) in the game's RomFS or code; give one with --firmware\n");
        return std::nullopt;
    }

    return firmware;
}

// Rips every sound archive of a game in archive mode, or the one --archive names. Returns the exit code.
int RipGameInArchiveMode(const std::string& input, const rip::GameFiles& game, const rip::GameProfile* profile,
                         const fs::path& out_dir, const Options& o, rip::FileNames& names)
{
    if (!profile)
    {
        std::fprintf(Progress(), "no driver profile for this game: ripping in archive mode\n");
    }

    std::fprintf(stderr, "%s", kArchiveModeNotice);

    const std::optional<FirmwareFile> firmware = ChooseGameFirmware(game, profile, o);
    if (!firmware)
    {
        return 1;
    }

    // The effects that the game puts on the aux buses go into each rip (FindGameEffects, by the game's program ID).
    const nnsnd::AuxEffectLists effects = EffectsOfGame(FindGameEffects(game.ProgramId()));

    // Each archive gets its library, named after the game and, in a game of several archives, the archive. An
    // archive that can't be ripped doesn't stop the others.
    ArchiveRip input_rip{out_dir, names, o, GameName(o, input)};
    const std::vector<std::string> archives = game.SoundArchives();
    const auto rip_one = [&](std::size_t, const std::string& path, std::vector<uint8_t> bytes) -> long long
    {
        const std::vector<rip::FileChunk> groups =
            ntdlib::rip::GroupsOfGame<rip::FileChunk>(bytes, path, game.romfs_files, game.read_romfs, kSarOptions);
        const std::string lib_base =
            archives.size() == 1 ? input_rip.game_name : input_rip.game_name + " " + fs::path(path).stem().string();
        const RippedArchive ripped =
            RipArchive(input_rip, lib_base, {path, std::move(bytes)}, groups, *firmware, effects);
        if (ripped.minis >= 0 && ripped.picked)
        {
            std::fprintf(
                Progress(), "%s\n",
                xsflib::cli::RipSummary(path, static_cast<std::size_t>(ripped.minis), kMiniWord, ripped.skipped)
                    .c_str());
        }

        return ripped.minis;
    };
    const xsflib::cli::ArchivesRipped ripped =
        xsflib::cli::RipEachArchive(archives, o, game.read_romfs, rip_one, input_rip.matched);
    if (ripped.exit_code)
    {
        return *ripped.exit_code;
    }

    xsflib::cli::ReportRip(input, out_dir, ripped.minis, kMiniWord, "");

    return ripped.failed ? 1 : 0;
}

// Game mode with a reverb (rip::GameProfile::reverb): the reverb rings on after each sequence that sends to it. The
// model doesn't play the reverb. Each such job gets the timing of a render of the library `lib` as a player plays it
// (rip::RingOut). The renders spread over several threads.
void RingOutReverb(std::vector<Job>& jobs, const ntdlib::sar::SoundArchive& archive, const std::vector<uint8_t>& lib,
                   unsigned threads)
{
    struct Ring
    {
        Job* job;
        std::string label; // for the warning of a failed render
        std::optional<rip::Timing> timing;
    };

    std::vector<Ring> rings;
    for (Job& job : jobs)
    {
        if (job.sequence && job.timing && rip::SendsToBusA(archive, archive.Sounds()[job.index]))
        {
            rings.push_back({&job, job.label, std::nullopt});
        }
    }

    if (rings.empty())
    {
        return;
    }

    std::fprintf(Progress(), "reverb: rendering %s with a send to aux bus A, for the lengths\n",
                 xsflib::Counted(rings.size(), "sound", "sounds").c_str());
    const auto ring_out = [&lib](Ring& ring)
    {
        ring.timing = rip::RingOut(lib, SoundId(*ring.job), *ring.job->timing);

        return true;
    };
    xsflib::cli::AnalysisSettings settings;
    settings.progress_every = 10;
    settings.progress = "rendered";
    xsflib::cli::AnalyzeLengths(rings, threads, ring_out, settings);

    for (const Ring& ring : rings)
    {
        ring.job->timing = ring.timing;
    }
}

// Rips the archive a game's driver profile names, running the game's sound code. Returns the exit code.
int RipGameInGameMode(const std::string& input, const rip::GameFiles& game, const rip::GameProfile& profile,
                      const fs::path& out_dir, const Options& o, rip::FileNames& names)
{
    const std::string game_name = GameName(o, input);
    std::fprintf(Progress(), "game: %s\n", profile.name);
    for (const auto& path : game.SoundArchives())
    {
        if (path != profile.archive)
        {
            std::fprintf(stderr, "note: %s isn't ripped (the profile covers %s; --mode archive rips every archive)\n",
                         path.c_str(), profile.archive);
        }
    }

    std::vector<uint8_t> archive_bytes, firmware;
    if (!game.read_romfs(profile.archive, archive_bytes) || !game.read_romfs(profile.firmware, firmware))
    {
        std::fprintf(stderr, "error: can't read %s or %s\n", profile.archive, profile.firmware);
        return 1;
    }

    const auto archive = ntdlib::sar::SoundArchive::Load(archive_bytes, kSarOptions);
    std::vector<Job> jobs = SelectSounds(archive, o, true);
    if (jobs.empty() && PicksSounds(o))
    {
        return xsflib::rip::NoSoundMatches(o.only_text, o.bgm);
    }

    const std::size_t silent =
        AnalyzeAndDropSilent(jobs, archive, {archive_bytes, archive.GroupFiles()}, firmware, {}, o);
    if (jobs.empty())
    {
        xsflib::cli::ReportRip(input, out_dir, 0, kMiniWord, SkippedText(0, silent));
        return 0;
    }

    // The library's archive contains the files that the ripped sounds play.
    const Tags common = xsflib::cli::RipTags(o, game_name, "3sf", "game");
    std::string error;
    const auto lib = rip::BuildLibrary(game, profile, SoundsOf(jobs), common, &error);
    if (!lib)
    {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }

    const std::optional<std::string> written = xsflib::cli::WriteLibrary(out_dir, names, game_name, *lib);
    if (!written)
    {
        return 1;
    }

    const std::string& lib_name = *written;

    if (o.lengths && profile.reverb.start != 0)
    {
        RingOutReverb(jobs, archive, *lib, o.jobs);
    }

    const auto build_mini = [&](const Job& job, const Tags& tags)
    {
        return rip::BuildMini(SoundId(job), lib_name, tags);
    };
    const int count = xsflib::cli::WriteMinis(out_dir, names, jobs, common, xsflib::rip::LengthFrom::kFirstSound,
                                              "3sf_sound", build_mini);
    if (count < 0)
    {
        return 1;
    }

    xsflib::cli::ReportRip(input, out_dir, static_cast<std::size_t>(count), kMiniWord, SkippedText(0, silent));

    return 0;
}

// Rips a game image or directory. Uses game mode if a driver profile exists, otherwise archive mode, unless --mode
// overrides the choice. Returns the exit code.
int RipGame(const std::string& input, const fs::path& out_dir, const Options& o, rip::FileNames& names)
{
    rip::GameFiles game;
    if (auto err = rip::LoadGame(input, game))
    {
        std::fprintf(stderr, "error: %s\n", err->c_str());
        return 1;
    }

    // The lines of --list go to the output stream, and the same line before a rip to the progress stream.
    std::FILE* const head = o.list ? Output() : Progress();
    std::fprintf(head, "program id %016llx, code.bin %zu bytes, CRC-32 %08x\n",
                 static_cast<unsigned long long>(game.ProgramId()), game.code.size(), game.CodeCrc32());
    const rip::GameProfile* profile = rip::FindProfile(game);
    if (o.list)
    {
        const auto archives = game.SoundArchives();
        std::fprintf(Output(), "%s:\n", xsflib::Counted(archives.size(), "sound archive", "sound archives").c_str());
        ntdlib::rip::ListArchives(archives, game.read_romfs, DescribeArchive);
        const auto firmware = rip::FindGameFirmware(game, profile);
        std::fprintf(Output(), "firmware: %s\n",
                     firmware ? FirmwareSource(*firmware).c_str() : "none found, so archive mode requires --firmware");
        if (profile)
        {
            std::fprintf(Output(), "profile: %s (game mode rips %s)\n", profile->name, profile->archive);
        }
        else
        {
            std::fprintf(Output(), "no driver profile for this game: archive mode only\n");
        }

        return 0;
    }

    const std::string mode = o.mode.empty() ? (profile ? "game" : "archive") : o.mode;
    if (mode == "game" && (!o.only_archive.empty() || !o.firmware.path.empty() || !o.variables.empty()))
    {
        std::fprintf(stderr, "error: --archive, --firmware and --var are for archive mode (--mode archive)\n");
        return 2;
    }

    if (mode == "game" && !profile)
    {
        std::fprintf(stderr, "error: no driver profile for this game (known: ");
        for (std::size_t i = 0; i < rip::KnownProfiles().size(); i++)
        {
            std::fprintf(stderr, "%s%s", i ? ", " : "", rip::KnownProfiles()[i].name);
        }
        std::fprintf(stderr, "); --mode archive rips its sound archives instead\n");
        return 1;
    }

    if (mode == "archive")
    {
        return RipGameInArchiveMode(input, game, profile, out_dir, o, names);
    }

    return RipGameInGameMode(input, game, *profile, out_dir, o, names);
}

// Takes 3sfrip's options that the frame doesn't have: --firmware and --var. Returns -1 for another option, 0 when it
// took the option, or 2 after an error.
int ParseOption(const std::string& a, const std::function<std::string()>& next, Options& o)
{
    if (a == "--firmware")
    {
        o.firmware.path = next();
        return 0;
    }

    if (a != "--var")
    {
        return -1;
    }

    return xsflib::cli::TakeVarOption(next(), o.variables);
}

// Rips one input. Returns the exit code.
int RipInput(const std::string& input, const Options& o, xsflib::cli::FileNameRegistries& names)
{
    // Another console's sound archive, named by ntdlib's kinds of archive.
    using Kind = ntdlib::sar::SoundArchiveKind;
    const std::string head = xsflib::rip::ReadHead(input, kHeadSize);
    const Kind kind = ntdlib::sar::SoundArchiveKindOf(head);
    if (kind != Kind::kCsar && kind != Kind::kOther)
    {
        return xsflib::cli::RefuseOtherConsole(input, ntdlib::sar::SoundArchiveKindName(kind),
                                               "3SF rips 3DS sound archives (CSAR, .bcsar)");
    }

    const fs::path out_dir = o.out_dir.empty() ? xsflib::rip::DefaultOutputDir(input, "_3sf") : fs::path(o.out_dir);
    rip::FileNames& out_names = xsflib::cli::NamesIn(names, out_dir, ".3sflib", ".mini3sf");
    if (kind == Kind::kCsar)
    {
        return RipLooseArchive(input, out_dir, o, out_names);
    }

    return RipGame(input, out_dir, o, out_names);
}

// Runs before the first input: reads the firmware that --firmware names and takes the firmware files out of the inputs.
// Returns 0, or the exit code.
int BeforeInputs(std::vector<std::string>& inputs, Options& o)
{
    // Teakra reports unmodelled MMIO accesses on stdout. --list prints to a copy of stdout.
    xsflib::cli::SetOutput(ntdlib::ctr::SilenceStdout());

    if (!o.firmware.path.empty() && !ReadFirmwareFile(o.firmware.path, o.firmware.bytes))
    {
        return 1;
    }

    return TakeFirmwareInputs(inputs, o);
}

} // namespace

int main(int argc, char** argv)
{
    xsflib::cli::RipTool<Options> tool;
    tool.name = "3sfrip";
    tool.version = THREESF_VERSION;
    tool.suffix = "_3sf";
    tool.description = {
        "Rips each input into a .3sflib and a .mini3sf for each sound. An input is a decrypted 3DS game (.3ds, .cci, "
        ".cxi or .cia), an extracted game folder or a sound archive (.bcsar). A sound archive requires a DSP firmware "
        "file (.cdc): give one along with the archive, or put one in the archive's folder. An archive's group files "
        "(.bcgrp) are found in the game, or in the archive's folder and the folders below it. Sounds that make no "
        "sound, and sequences whose data isn't all in the archive and its group files, are listed and skipped."};
    tool.list_help = "a game's sound archives and program ID";
    tool.mode_help =
        "Game mode runs the game's sound code and requires a driver profile for the game. It's the default "
        "when there's one. Archive mode plays the sound archives with 3SF's model of the SDK sound player.";
    tool.archive_help = "its RomFS path";
    tool.bgm_help =
        ": the sounds whose labels mark them as BGM, jingles or fanfares, and the sequences with 3 tracks or "
        "more and 50 notes or more. With --only, the music whose label matches.";
    tool.no_length_help =
        ". The analysis also finds the sequences that make no sound. Without it, only the sounds at a "
        "volume of 0 are skipped.";
    tool.options = {
        {"--firmware FILE",
         "the DSP firmware for archive mode: any 3DS game's dspaudio.cdc, or the dspfirm.cdc that "
         "homebrew dumps from a console"},
        {"--var N=V",
         "Archive mode: set variable N (0-15 the player's, 16-31 the global ones) to V before each "
         "sequence starts, for sequences that wait for the game. N and V can be hex (0x...). Repeat it "
         "for more variables."},
    };
    // Each analysis emulates 64 MiB of FCRAM. A 32-bit build has 2 GiB of address space and runs at most 8.
    tool.max_jobs_32bit = 8;
    tool.parse_option = ParseOption;
    tool.before_inputs = BeforeInputs;
    tool.rip_input = RipInput;

    return xsflib::cli::RunRipTool(tool, argc, argv);
}
