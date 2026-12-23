// Plugin di riconoscimento MP3.
#include "hfs_format_plugin.h"
#include "mp3.hpp"

extern "C" const hfs_fmt_plugin* hfs_format_plugin(void) {
    static const hfs_fmt_plugin P = {HFS_FMT_ABI, "mp3", 0, hfs::fmt::mp3::probe, nullptr, nullptr};
    return &P;
}
