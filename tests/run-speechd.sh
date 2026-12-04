#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Integration test: run speech-dispatcher with sd_spiel against the Spiel
# providers on a private session bus, with ALSA output going to a file.
#
#   run-speechd.sh SD_SPIEL SPIEL_CONF CLIENT_TEST_PY
#
# Needs speech-dispatcher, spd-say, dbus-run-session, gdbus, python3 with the
# speechd module, and a Spiel provider that the session bus can activate: by
# default org.espeak.Speech.Provider, whose .service file must be in
# $XDG_DATA_DIRS/dbus-1/services. Exits 77 (skip) if something is missing.
#
#   SPIEL_TEST_PROVIDER=ai.piper.Speech.Provider SPIEL_TEST_VOICE_PREFIX="Piper: "
#
# runs the same test against another provider (only its voices are offered).
set -u

module=$(realpath "$1") conf=$(realpath "$2") client=$(realpath "$3")

skip() { echo "SKIP: $*"; exit 77; }
for cmd in speech-dispatcher spd-say dbus-run-session gdbus python3; do
  command -v "$cmd" >/dev/null || skip "$cmd not found"
done
python3 -c 'import speechd' 2>/dev/null || skip "python3 speechd module not found"

# libespeak-ng (through pcaudiolib) connects to PulseAudio in espeak_Initialize
# even when it only synthesizes to memory; on a headless machine with an
# unresponsive sound server that stalls the eSpeak provider's start for ~30 s.
# Nothing here should play audio directly, so point it at nothing.
export PULSE_SERVER=${SPIEL_TEST_PULSE_SERVER:-unix:/nonexistent}

if [ -z "${SPIEL_TEST_IN_BUS:-}" ]; then
  # own session bus, so providers are activated from XDG_DATA_DIRS
  SPIEL_TEST_IN_BUS=1 exec dbus-run-session -- "$0" "$@"
fi

provider=${SPIEL_TEST_PROVIDER:-org.espeak.Speech.Provider}
export SPIEL_TEST_VOICE_PREFIX=${SPIEL_TEST_VOICE_PREFIX:-eSpeak NG: }
provider_path=/$(echo "$provider" | tr . /)

found=
IFS=: read -ra dirs <<< "${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
for d in "${dirs[@]}"; do
  [ -e "$d/dbus-1/services/$provider.service" ] && found=1
done
[ -n "$found" ] || skip "$provider is not installed"

tmp=$(mktemp -d)
spd_pid=
provider_pid() {
  gdbus call --session -d org.freedesktop.DBus -o /org/freedesktop/DBus \
    -m org.freedesktop.DBus.GetConnectionUnixProcessID "$provider" 2>/dev/null \
    | sed -n 's/^(uint32 \([0-9]*\),)$/\1/p'
}
cleanup() {
  [ -n "$spd_pid" ] && kill "$spd_pid" 2>/dev/null
  # a provider outlives the session bus and would keep our output open
  pid=$(provider_pid); [ -n "$pid" ] && kill "$pid" 2>/dev/null
  if [ "${KEEP_TMP:-}" ]; then echo "kept $tmp"; else rm -rf "$tmp"; fi
}
trap cleanup EXIT

# The eSpeak provider sometimes hangs at start-up (an async-io deadlock in
# its voices watcher thread) and then never answers. Make sure the provider
# answers before speech-dispatcher's module asks it for voices; restart it
# if not.
provider_ok=
for attempt in 1 2 3 4 5; do
  if timeout 15 gdbus call --session -d "$provider" \
      -o "$provider_path" -m org.freedesktop.DBus.Properties.Get \
      org.freedesktop.Speech.Provider Name >/dev/null 2>&1; then
    provider_ok=1; break
  fi
  echo "$provider not answering (attempt $attempt), restarting it"
  pid=$(provider_pid)
  [ -n "$pid" ] && kill "$pid"
  sleep 0.5
done
[ -n "$provider_ok" ] || { echo "FAIL: $provider does not answer"; exit 1; }


mkdir -p "$tmp/home" "$tmp/conf/modules" "$tmp/modules" "$tmp/log"
audio=$tmp/audio.raw
: > "$audio"
# All ALSA playback of speech-dispatcher goes to $audio (S16LE mono, raw).
cat > "$tmp/home/.asoundrc" <<EOF
pcm.!default {
  type file
  slave.pcm "null"
  file "$audio"
  format "raw"
}
EOF
ln -s "$module" "$tmp/modules/sd_spiel"
sed 's/^Debug 0/Debug 1/' "$conf" > "$tmp/conf/modules/spiel.conf"
echo "SpielProviders \"$provider\"" >> "$tmp/conf/modules/spiel.conf"
cat > "$tmp/conf/speechd.conf" <<EOF
LogLevel 4
AudioOutputMethod "alsa"
AudioALSADevice "default"
DefaultModule spiel
DefaultLanguage "en"
DefaultRate 0
AddModule "spiel" "sd_spiel" "spiel.conf"
EOF

sock=$tmp/speechd.sock
HOME=$tmp/home speech-dispatcher -s -t 0 -C "$tmp/conf" -m "$tmp/modules" \
  -L "$tmp/log" -S "$sock" -c unix_socket -P "$tmp/speechd.pid" >"$tmp/log/stdout" 2>&1 &
spd_pid=$!
for _ in $(seq 600); do [ -S "$sock" ] && break; sleep 0.1; done
[ -S "$sock" ] || { echo "speech-dispatcher did not start"; cat "$tmp/log/"*; exit 1; }
export SPEECHD_ADDRESS=unix_socket:$sock

fail=0
dump_logs() {
  echo "---- speech-dispatcher log"; tail -n 40 "$tmp/log/speech-dispatcher.log" 2>/dev/null
  echo "---- sd_spiel log"; tail -n 40 "$tmp/log/spiel.log" 2>/dev/null
}

echo "# spd-say -o spiel -L"
list=$(timeout 60 spd-say -o spiel -L)
echo "$list" | head -n 5
nvoices=$(echo "$list" | grep -c -F "$SPIEL_TEST_VOICE_PREFIX")
echo "$provider voices listed: $nvoices"
if [ "$nvoices" -lt 1 ]; then echo "FAIL: no Spiel voices listed"; fail=1; fi

echo "# spd-say -o spiel -w"
before=$(stat -c %s "$audio")
timeout 60 spd-say -o spiel -w "Hello from Spiel, through speech dispatcher."
rc=$?
after=$(stat -c %s "$audio")
stats=$(python3 - "$audio" "$before" <<'EOF'
import array, math, sys
data = open(sys.argv[1], 'rb').read()[int(sys.argv[2]):]
s = array.array('h'); s.frombytes(data[:len(data) // 2 * 2])
rms = math.sqrt(sum(x * x for x in s) / len(s)) if s else 0
peak = max((abs(x) for x in s), default=0)
print(f"{len(s)} {rms:.1f} {peak}")
EOF
)
read -r samples rms peak <<< "$stats"
echo "spd-say exit $rc: $samples samples, rms $rms, peak $peak"
if [ "$rc" -ne 0 ] || [ "$samples" -lt 11025 ] || [ "${rms%.*}" -lt 200 ]; then
  echo "FAIL: spd-say did not produce non-silent audio"; fail=1
fi

echo "# speechd client test (marks, stop, rate, voices, chars)"
SPIEL_TEST_AUDIO=$audio timeout 180 python3 "$client" || fail=1

[ "$fail" -eq 0 ] || dump_logs
exit $fail
