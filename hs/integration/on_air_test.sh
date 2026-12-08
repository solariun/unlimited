#!/usr/bin/env bash
# On-air test of the HS modem with a real radio: one radio, its own receive
# audio as the loopback (the radio's transmit monitor on its USB audio), or a
# second receiver on --input.
#
#   hs/integration/on_air_test.sh --call N0CALL [--profiles ssb,nfm,wfm] [--out DIR]
#       [--modes all] [--frame-seconds 5] [--level 0] [--dry-run] [--yes]
#       -- <sound card and PTT options of unlimited_hs_radio>
#
# Per profile it runs, pausing so the radio can be set up in between:
#   1. levels  (receive only, nothing sent): set the USB/line receive level
#   2. tune    (10 s on the air): set ALC to zero and the power you want
#   3. tx      the ladder, every mode from the most robust to the fastest,
#              recording the input meanwhile; then rx checks every byte of that
#              recording against the known test content
# Everything lands in DIR (default on_air_<date>_<time>): the audio sent, the
# audio heard, a report per profile and summary.md.
#
# --dry-run needs no radio: the sound card is replaced by files and the
# loopback by the channel simulator (ssb: HF moderate fading at 26 dB SNR;
# nfm/wfm: the simulator's FM link of that kind; all with 37 Hz offset and
# 40 ppm), so the whole procedure can be rehearsed before the radio is there.
#
# Examples (macOS, IC-7300 on USB, CI-V keying):
#   bin/unlimited_hs_radio --list-devices
#   hs/integration/on_air_test.sh --call N0CALL -- -d "coreaudio:USB Audio CODEC" \
#       --ptt icom --ptt-device /dev/cu.usbserial-110 --cat-rate 115200
#   hs/integration/on_air_test.sh --call N0CALL --dry-run

set -u

here=$(cd "$(dirname "$0")/../.." && pwd)
radio="$here/bin/unlimited_hs_radio"
channel="$here/bin/unlimited_hs_channel"

call=""
profiles="ssb,nfm,wfm"
out=""
modes="all"
frame_seconds=5
level=0
dry=0
yes=0
radio_opts=()

usage() { sed -n '2,27p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --call) call="${2:-}"; shift 2 ;;
        --profiles) profiles="${2:-}"; shift 2 ;;
        --out) out="${2:-}"; shift 2 ;;
        --modes) modes="${2:-}"; shift 2 ;;
        --frame-seconds) frame_seconds="${2:-}"; shift 2 ;;
        --level) level="${2:-}"; shift 2 ;;
        --dry-run) dry=1; shift ;;
        --yes) yes=1; shift ;;
        -h|--help) usage 0 ;;
        --) shift; radio_opts=("$@"); break ;;
        *) echo "unknown option: $1" >&2; usage ;;
    esac
done

[ -n "$call" ] || { echo "give --call (your callsign: every frame carries it as the station ID)" >&2; usage; }
[ -x "$radio" ] || { echo "build it first: make bin/unlimited_hs_radio bin/unlimited_hs_channel" >&2; exit 1; }
if [ "$dry" = 0 ] && [ ${#radio_opts[@]} -eq 0 ]; then
    echo "give the radio's sound card and PTT after --, e.g. -- -d coreaudio:2 --ptt icom --ptt-device /dev/cu.usbserial-110" >&2
    echo "(or --dry-run to rehearse with no radio); the sound devices here:" >&2
    "$radio" --list-devices >&2
    exit 2
fi
[ -n "$out" ] || out="on_air_$(date +%Y%m%d_%H%M%S)"
mkdir -p "$out" || exit 1

pause() {
    [ "$yes" = 1 ] && return 0
    printf '\n%s\n  Enter to go on, s to skip this step, q to stop: ' "$1"
    local a
    read -r a </dev/tty || a=q
    case "$a" in
        q|Q) echo "stopped"; exit 0 ;;
        s|S) return 1 ;;
    esac
    return 0
}

radio_setup() {
    case "$1" in
        ssb) echo "Radio: USB (upper sideband) on a clear frequency, DATA mode (USB-D) if it has one, filter
  3 kHz or wider, compression, NB/NR and equalizers off. The test needs 359..2609 Hz of audio." ;;
        nfm) echo "Radio: FM, narrow (12.5 kHz) or the data-port FM path (no pre-emphasis), squelch open
  or off, tone squelch off. The test needs 328..3016 Hz of audio." ;;
        wfm) echo "Radio: FM, wide (25 kHz deviation channel, e.g. a 9600-baud data port / flat audio),
  squelch off. The test needs 258..5648 Hz of flat audio at 24 kHz sampling; a voice path
  with 300..3000 Hz filtering will lose the upper modes." ;;
    esac
}

summary="$out/summary.md"
{
    echo "# HS on-air test, $(date '+%Y-%m-%d %H:%M %Z')"
    echo
    echo "- station: $call"
    echo "- profiles: $profiles; modes: $modes; frame length: ${frame_seconds} s; level: ${level} dB"
    if [ "$dry" = 1 ]; then
        echo "- dry run: no radio; loopback = channel simulator (ssb: moderate fading, 26 dB SNR; nfm/wfm: the FM preset; +37 Hz, 40 ppm)"
    else
        echo "- radio options: ${radio_opts[*]}"
    fi
    echo
} >"$summary"

IFS=',' read -r -a plist <<<"$profiles"
for p in "${plist[@]}"; do
    case "$p" in ssb|nfm|wfm) ;; *) echo "unknown profile: $p (ssb, nfm, wfm)" >&2; exit 2 ;; esac
    echo
    echo "=================================================================== $p"
    sent="$out/${p}_sent.wav"
    heard="$out/${p}_heard.wav"
    report="$out/${p}_report.md"
    common=(--profile "$p" --call "$call" --level "$level")

    if [ "$dry" = 1 ]; then
        "$radio" tx "${common[@]}" --modes "$modes" --frame-seconds "$frame_seconds" --gap 1 \
            --output null --ptt vox --save "$sent" >/dev/null || exit 1
        case "$p" in
            ssb) chan=(--preset moderate --snr 26) ;;  # HF skywave, moderate fading
            *) chan=(--preset "$p") ;;                 # an FM link: discriminator, de-emphasis, its own noise
        esac
        "$channel" "$sent" "$heard" "${chan[@]}" --cfo 37 --ppm 40 >/dev/null || exit 1
    else
        radio_setup "$p"
        if pause "Step 1/3 ($p): receive levels for 15 s, nothing is sent. With the radio on a quiet
  channel, set its USB/line receive level so the noise reads about -40..-30 dBFS."; then
            "$radio" levels --profile "$p" --seconds 15 "${radio_opts[@]}"
        fi
        if pause "Step 2/3 ($p): TUNE, 10 s ON THE AIR (station ID in every frame). Into a dummy load
  or on a clear frequency: set the radio's ALC to zero (no ALC action) at the power you
  want; if it clips, rerun with --level -3. Turn the transmit MONITOR on: on one radio
  it is the loopback the next step records."; then
            "$radio" tune "${common[@]}" --seconds 10 "${radio_opts[@]}" || exit 1
        fi
        if ! pause "Step 3/3 ($p): the ladder, ON THE AIR, every mode once (Ctrl-C stops between frames)."; then
            continue
        fi
        "$radio" tx "${common[@]}" --modes "$modes" --frame-seconds "$frame_seconds" --gap 1 \
            --save "$sent" --record "$heard" "${radio_opts[@]}" || exit 1
    fi

    echo "--- checking every byte of $heard"
    "$radio" rx --profile "$p" --input "wav:$heard" --report "$report" >/dev/null
    {
        echo "## $p"
        echo
        if [ -s "$report" ]; then cat "$report"; else echo "(no report: nothing recorded)"; fi
        echo
    } >>"$summary"
    [ -s "$report" ] && cat "$report"
done

cat >>"$summary" <<'EOF'
## Reading it

- **Codewords good** a/b: of the b LDPC codewords in the frame, a passed their CRC. A codeword
  that fails is dropped whole, so **Wrong** must be 0; anything else is a bug, report it.
- **Net bit/s** counts only bytes that arrived and matched, over the frame's airtime: the speed
  that mode really delivered on this path. The fastest mode with all codewords good is the
  path's speed.
- **Mean SNR** is the receiver's estimate; compare it with the thresholds in hs/README.md §6.2.
  On a one-radio loopback the SNR measures the transmit chain (ALC, clipping, sound card), not
  a radio channel.
EOF

echo
echo "done: $out (summary.md, <profile>_report.md, <profile>_sent.wav, <profile>_heard.wav)"
