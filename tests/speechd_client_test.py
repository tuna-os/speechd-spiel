# SPDX-License-Identifier: GPL-2.0-or-later
"""Drive speech-dispatcher with the spiel module through the Python client.

Run by run-speechd.sh, which sets SPEECHD_ADDRESS and SPIEL_TEST_AUDIO (the
raw S16LE file all audio is played into).
"""

import array
import math
import os
import sys
import threading
import time

import speechd
from speechd import CallbackType as CB

AUDIO = os.environ["SPIEL_TEST_AUDIO"]
PREFIX = os.environ.get("SPIEL_TEST_VOICE_PREFIX", "eSpeak NG: ")
failures = []


def check(cond, what):
    print(("ok   " if cond else "FAIL ") + what)
    if not cond:
        failures.append(what)


def audio_size():
    return os.stat(AUDIO).st_size


def rms_since(offset):
    with open(AUDIO, "rb") as f:
        f.seek(offset)
        data = f.read()
    s = array.array("h")
    s.frombytes(data[: len(data) // 2 * 2])
    return math.sqrt(sum(x * x for x in s) / len(s)) if s else 0.0


class Recorder:
    def __init__(self):
        self.events = []
        self.done = threading.Event()

    def __call__(self, kind, index_mark=None):
        self.events.append((kind, index_mark, time.monotonic()))
        if kind in (CB.END, CB.CANCEL):
            self.done.set()

    def kinds(self):
        return [k for k, _, _ in self.events]

    def marks(self):
        return [m for k, m, _ in self.events if k == CB.INDEX_MARK]

    def time_of(self, kind):
        return next((t for k, _, t in self.events if k == kind), None)


ALL = (CB.BEGIN, CB.END, CB.CANCEL, CB.PAUSE, CB.RESUME, CB.INDEX_MARK)


def speak(client, text, timeout=60):
    rec = Recorder()
    client.speak(text, callback=rec, event_types=ALL)
    rec.done.wait(timeout)
    time.sleep(0.3)  # let the server flush its audio
    return rec


client = speechd.SSIPClient("spiel-test")
client.set_output_module("spiel")
client.set_language("en")

# voices
voices = client.list_synthesis_voices()
names = {v[0] for v in voices}
check(any(n.startswith(PREFIX) for n in names), f"voices listed ({len(voices)})")
en = client.list_synthesis_voices(language="en")
check(len(en) > 0, f"voices filtered by language en ({len(en)})")

# plain speech
start = audio_size()
rec = speak(client, "This is a plain sentence.")
check(rec.kinds()[:1] == [CB.BEGIN] and rec.kinds()[-1:] == [CB.END], f"begin/end events {rec.kinds()}")
check(rms_since(start) > 200, "plain speech is not silent")

# index marks: the client's own marks in SSML, plus the server's sentence marks
client.set_data_mode(speechd.DataMode.SSML)
start = audio_size()
rec = speak(client, '<speak>First part. <mark name="one"/>Second part. <mark name="two"/>Third part.</speak>')
client_marks = [m for m in rec.marks() if not m.startswith("__spd_")]
check(client_marks == ["one", "two"], f"index marks in order {rec.marks()}")
kinds = rec.kinds()
check(kinds[0] == CB.BEGIN and kinds[-1] == CB.END, "marks between begin and end")
check(rms_since(start) > 200, "SSML speech is not silent")
client.set_data_mode(speechd.DataMode.TEXT)

# stop: how fast does speech-dispatcher report the cancel, and does audio stop
long_text = " ".join(["This is a long paragraph that keeps the synthesizer busy."] * 12)
rec = Recorder()
client.speak(long_text, callback=rec, event_types=ALL)
t0 = time.monotonic()
while rec.time_of(CB.BEGIN) is None and time.monotonic() - t0 < 30:
    time.sleep(0.005)
time.sleep(0.3)
t_stop = time.monotonic()
client.stop()
rec.done.wait(10)
t_cancel = rec.time_of(CB.CANCEL)
check(t_cancel is not None, "stop reports CANCEL")
if t_cancel is not None:
    print(f"     stop -> CANCEL event: {(t_cancel - t_stop) * 1000:.1f} ms")
size_after_stop = audio_size()
time.sleep(1.0)
check(audio_size() == size_after_stop, "no audio after stop")

# speak right after stop (a screen reader's key echo)
t0 = time.monotonic()
rec = speak(client, "Next.")
t_begin = rec.time_of(CB.BEGIN)
check(rec.kinds()[-1:] == [CB.END], f"speech after stop completes {rec.kinds()}")
if t_begin:
    print(f"     speak -> BEGIN after a stop: {(t_begin - t0) * 1000:.1f} ms")

# rate: +100 must be clearly faster than 0
sentence = "The quick brown fox jumps over the lazy dog."
lengths = {}
for rate in (0, 100):
    client.set_rate(rate)
    start = audio_size()
    speak(client, sentence)
    lengths[rate] = audio_size() - start
client.set_rate(0)
ratio = lengths[0] / max(1, lengths[100])
# about 2.5 with the default SpielMaxRate; far more means truncated audio
check(1.6 < ratio < 4.0, f"rate +100 is faster (length ratio {ratio:.2f})")

# pitch and volume are applied (audio still produced, volume scales level)
client.set_pitch(80)
start = audio_size()
speak(client, sentence)
check(rms_since(start) > 200, "pitch +80 speaks")
client.set_pitch(0)
levels = {}
for vol in (100, -50):
    client.set_volume(vol)
    start = audio_size()
    speak(client, sentence)
    levels[vol] = rms_since(start)
client.set_volume(100)
check(levels[-50] < levels[100] * 0.5, f"volume -50 is quieter ({levels[-50]:.0f} < {levels[100]:.0f})")

# characters and keys
start = audio_size()
client.char("a")
time.sleep(1.5)
client.key("shift_a")
time.sleep(1.5)
check(rms_since(start) > 100, "char and key are spoken")

# explicit voice selection
variant = next((v[0] for v in voices if v[0].startswith(PREFIX)), None)
if variant:
    client.set_synthesis_voice(variant)
    start = audio_size()
    rec = speak(client, sentence)
    check(rms_since(start) > 200 and rec.kinds()[-1:] == [CB.END], f"synthesis_voice {variant!r} speaks")

client.close()
if failures:
    print(f"{len(failures)} failure(s)")
    sys.exit(1)
print("all passed")
