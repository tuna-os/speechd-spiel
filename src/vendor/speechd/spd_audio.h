/* SPDX-License-Identifier: BSD-2-Clause
 *
 * speechd installs spd_module_main.h, which includes <spd_audio.h>, but not
 * spd_audio.h itself. The module helper only needs the AudioTrack and
 * AudioFormat types, which come from the installed spd_audio_plugin.h. */
#ifndef SPEECHD_SPIEL_SPD_AUDIO_H
#define SPEECHD_SPIEL_SPD_AUDIO_H
#include <spd_audio_plugin.h>
#endif
