// SPDX-License-Identifier: MIT

// 3sfplay: renders .3sf/.mini3sf files to WAV or FLAC at the native 32728 Hz, on xsflib's play tool
// (xsflib/cli/play.h). The frame gives the options: -o for the output file of a single input, the times in place of the
// tags, the fade's curve, the album settings, --info and --version.
//
// The files are rendered one after another, and one that fails doesn't stop the rest. A .3sflib among them is skipped:
// it's a library that the others load. Dropping files on the program gives it the files as inputs.

#include "ntdlib/ctr/dsp/quiet_stdout.h"
#include "xsflib/cli/play.h"

#include "threesf/player.h"

using namespace threesf;

int main(int argc, char** argv)
{
    xsflib::cli::PlayTool<Player> tool;
    tool.name = "3sfplay";
    tool.version = THREESF_VERSION;
    tool.description = {
        "Renders each .mini3sf (or .3sf) file to a WAV file next to it, at the DSP's native 32728 Hz, "
        "using its length and fade tags. Libraries (.3sflib), which the .mini3sf files load, are "
        "skipped.",
        xsflib::cli::DropParagraph("3sfplay", "3sfplay")};
    tool.library_extension = ".3sflib";
    tool.mini_extension = ".mini3sf";
    tool.a_file = "a 3SF file";
    tool.describe_set = xsflib::cli::DescribeLoadedChunks<Player>;
    // Teakra prints to stdout. --info prints to a copy of stdout, and the renders' messages go to stderr.
    tool.before_inputs = []
    {
        xsflib::cli::SetOutput(ntdlib::ctr::SilenceStdout());
    };

    return xsflib::cli::RunPlayTool(tool, argc, argv);
}
