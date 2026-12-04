# Upstream PR: brailcom/speechd

Ready to paste as the description of a PR to `brailcom/speechd` that adds
this module as `src/modules/spiel.c` (plus `segment.c`/`.h`,
`config/modules/spiel.conf` and the configure/Makefile.am glue for an
optional libspiel dependency). Nothing has been posted upstream; the
owner decides whether and when.

---

## Add a Spiel output module (sd_spiel)

Closes #878 (as the "module" alternative discussed there).

Spiel (libspiel) lets speech providers run as D-Bus services, for example
from Flatpak or Snap, and Orca already speaks through it. This module makes
every Spiel provider on the session bus available to Speech Dispatcher
clients, as voices of one `spiel` module.

### Behaviour

- **Voices**: a flat list, as requested in #878: each Spiel voice is
  `<provider>: <voice>` (`eSpeak NG: Adam`, `Piper: lessac (medium)`), once
  per language it speaks. Multilingual voices (eSpeak NG variants speak
  ~130 languages) are listed once, under the language asked for in
  `LIST VOICES <lang>` when they speak it, otherwise as `mul`.
- **Voice choice**: `synthesis_voice` by name, else by language: libspiel's
  own settings (`org.monotonous.libspiel`, shared with Orca's Spiel
  backend), then an exact language match, then the same primary language.
- **Parameters**: rate, pitch and volume map linearly from −100..100 to
  Spiel's factors (configurable), language is passed to the provider,
  `spelling_mode`, `CHAR`, `KEY`, sound icons are supported.
- **Audio** goes through the server (`audio_output_method=server`): libspiel's
  sink is an appsink and buffers are sent as `705 AUDIO` frames from the
  streaming thread, so the user's audio settings, index-mark synchronisation
  and pause-at-mark all come from the server.
- **Index marks**: from the provider's stream when the voice reports SSML
  marks; otherwise the message is split at its marks (other SSML kept
  balanced) and each mark is reported after the audio before it.
- **Stop/pause** cancel the Spiel speaker; nothing is sent after 703/704.

It is written against `spd_module_main.h` like
`skeleton0_espeak-ng-async-server.c`; `module_loop()` runs a GLib main loop
that feeds stdin to `module_process()`.

### Tests

`tests/run-speechd.sh` runs a private speech-dispatcher with the module
against the eSpeak Spiel provider on a private session bus, with ALSA output
written to a file: `spd-say -o spiel -L` lists voices, `spd-say -o spiel -w`
produces non-silent audio, and a Python client checks begin/end, index marks
in order, stop (7–14 ms to CANCEL, no audio afterwards), rate, pitch,
volume, characters/keys and voice selection. The same test passes against
the Piper provider (provider-reported marks).

### Two small changes to the module helper

Included in this PR as separate commits:

1. `cmd_list_voices()`: a voice language without `-` (e.g. `mul`) made
   `dash - language` a NULL pointer subtraction; use the whole length then.
2. Optional weak hook `module_list_voices_for(language, variant)`, called
   instead of `module_list_voices()` when a module defines it, so a module
   can list multilingual voices under the requested language. The helper
   still filters the result.

And one packaging note: the installed `spd_module_main.h` includes
`<spd_audio.h>`, which is not installed (only `spd_audio_plugin.h` is), so
out-of-tree modules cannot use the installed header as is; Debian and Ubuntu
also do not ship `libspeechd_module`.
