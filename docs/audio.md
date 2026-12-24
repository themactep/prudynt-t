Audio
=====

Audio Output FIFO
-----------------

Prudynt exposes a text-based FIFO at `/run/prudynt/audio_out` whenever `audio.spk_enabled` is true.
Each line written into the FIFO is treated as a standalone command:

- `PLAY url=<url> [format=pcm|wav|aac|opus|mp3|flac] [rate=16000] [vol=NN] [gain=NN] [append=0|1] [loop=1] [delay=0]` – Plays a 16-bit mono PCM file. `path=` is accepted as a backwards-compatible alias for file-based assets, but `url=` better reflects that inputs may live on local storage or remote transports handled by prudynt.
  - WAV files are auto-detected (or `format=wav`) and their embedded sample-rate is honored; raw PCM defaults to the active playback rate (16 kHz or 48 kHz, following `audio.mic_hq`) unless `rate=` is provided;
  - AAC/ADTS files can be auto-detected by their `.aac`/`.adts` suffix or forced with `format=aac`;
  - Opus-in-Ogg assets (`.opus`/`.oga`/`.ogg`) can likewise be auto-detected or explicitly selected with `format=opus`;
  - MP3 assets (`.mp3`, `.mp2`, `.mpeg`) are auto-recognized through their extensions or by scanning for ID3/sync words;
  - FLAC files (`.flac`) are detected by the `fLaC` marker;
  Either format can also be forced via `format=mp3`/`format=flac`.
  If no helpful extension is present the FIFO inspects file contents, looking for RIFF/WAVE, ADTS sync words, Ogg BOS pages with `OpusHead`, FLAC magic, or MP3 sync words to pick the right decoder.
  Non-mono inputs are averaged to mono and resampled to the active playback rate, and codec-specific metadata (Opus pre-skip, FLAC sample-rate, MP3 channel count) is honored before enqueueing.
  When `append=0` (default) the pending queue is cleared before playback.
  `loop=N` re-queues the same asset up to 32 times (default 1) before moving on,
  `delay=MS` inserts up to 5000 ms of silence between loops, and volume/gain options apply before the first chunk.
- `STOP` – Flushes the playback queue and calls `IMP_AO_FlushChnBuf`, effectively interrupting whatever is queued.
- `MUTE <0|1>` – Toggles the hardware mute flag via `IMP_AO_SetVolMute`. Accepts the same forms as other commands (e.g. `MUTE value=on`, `MUTE 0`). When muted, queued samples remain buffered so `MUTE 0` resumes audio from wherever playback currently is.
- `VOLUME <value>` / `GAIN <value>` – Immediate adjustments without requiring audio data; values are clamped to the same ranges accepted in `thingino.json` (volume -30..120, gain 0..31).
- `SET volume=<value> gain=<value>` – Convenience variant that can set one or both parameters on a single line.

All arguments must use `key=value` tokens separated by whitespace (e.g. `PLAY url=/tmp/tada.wav volume=70 loop=2`), mirroring the MP4 control FIFO style. Responses are logged via `AudioOutputControl`, so invoking `tail -f /var/log/prudynt.log` helps diagnose parse failures.

Decoder Coverage
-----------------

The firmware now ships four fixed-point decoder families for FIFO playback:

- Helix AAC (HE-AAC/LATM) via `libhelix-aac`, used for `format=aac` and ADTS detection.
- Helix MP3 via `libhelix-mp3`, used for `format=mp3`/`format=mpeg` inputs.
- Xiph FLAC via the lightweight port bundled in `libflac`, used for `format=flac`.
- Xiph Opus via upstream `libopus`, used for `format=opus` (Ogg-wrapped) inputs.

Each decoder installs its shared object into `/usr/lib` and exposes headers in staging, so prudynt links dynamically without adding extra runtime daemons. If a format is unavailable it can be toggled off in Buildroot by deselecting the corresponding `BR2_PACKAGE_LIBHELIX_*`, `BR2_PACKAGE_LIBFLAC`, or `BR2_PACKAGE_OPUS` option.

T23 G.711 Backchannel
--------------------

On T23, RTSP backchannel PCMU and PCMA payloads are expanded to signed 16-bit
PCM in software before the existing resampling and speaker output stages.
This avoids using the IMP ADEC channel for these formats during playback.
Repeated G.711 sessions with video active triggered SIGSEGV on Sonoff CAM-PT2
T23N hardware when using the IMP decoder path.

AAC and Opus decoding, codec advertisement and other platforms are unchanged.
A client must negotiate PCMU or PCMA to use this workaround. For clients that
prefer the first supported codec, the existing `audio.backchannel_codec_order`
setting can put `["PCMU", "PCMA"]` first. Other compiled-in formats remain
advertised, so confirm which codec the client actually sends. This is an optional
workaround setting, not a new default. Microphone capture is a separate path.

The hardware-independent decoder check covers all 256 codewords of each format
and the buffer overloads. It runs as part of `tests/run_host_tests.sh`; compile
it alone with:

```
c++ -std=c++20 -Wall -Wextra -Werror -Isrc tests/test_g711.cpp -o /tmp/test_g711
/tmp/test_g711
```

Talk-back Echo Suppression
--------------------------

During two-way talk the camera microphone picks up the voice coming out of
its own speaker, so the person talking hears themselves echoed back a moment
later. With `audio.mic_duck_enabled` set, prudynt silences the microphone
while audible speaker audio plays, plus a short hold for room reverb:

```
jct /etc/prudynt.json set audio.mic_duck_enabled true
jct /etc/prudynt.json set audio.mic_duck_hold_ms 400   # optional
```

| Key | Default | Range | Meaning |
|-----|---------|-------|---------|
| `audio.mic_duck_enabled` | `false` | bool | Mute the mic while the speaker plays |
| `audio.mic_duck_hold_ms` | `400` | 0 to 5000 | Extra mute time after playback ends |

- The speaker path records when each queued frame will finish playing:
  `IMP_AO_SendFrame` returns once a frame is queued, which can be well ahead
  of real time, so the mute follows the queued sample count rather than the
  send time. Frames whose peak stays below about -40 dBFS do not count.
- Every microphone consumer (RTSP, WebRTC, recordings and the tap FIFO) gets
  digital silence while muted. The conversation becomes half duplex: sound
  near the camera is not heard while the far end is talking.
- Raise `audio.mic_duck_hold_ms` if an echo tail is still audible after the
  far end stops talking; lower it if the start of a reply gets clipped.
- Both keys are read on every microphone frame, so changes through the JSON
  API apply immediately without restarting audio.

Microphone Tap
---------------

Prudynt can expose the live microphone feed over a local FIFO so that wake-word
detectors or other tooling can consume raw PCM without touching RTSP or the
network stack. Set the following keys in `/etc/prudynt.json` and restart the
service:

```
jct /etc/prudynt.json set audio.tap_enabled true
jct /etc/prudynt.json set audio.tap_path /run/prudynt/audio_in.pcm   # optional
service prudynt restart
```

- The FIFO defaults to `/run/prudynt/audio_in.pcm` (mode `0660`).
- Audio is always little-endian signed 16-bit PCM, mono. The sample rate
  follows the microphone configuration: **16 kHz by default**, or 48 kHz when
  `audio.mic_hq` is set to true.
- The writer never blocks: if no reader is attached or a consumer falls behind,
  samples are dropped so the capture thread keeps up.

Reading from the tap is just standard FIFO consumption. For example, to monitor
the stream with SoX (adjust `-r` to match your mic sample rate):

```
sox -t raw -b 16 -e signed-integer -c 1 -r 16000 \
    /run/prudynt/audio_in.pcm -d
```

You can also point analysis tools (e.g. `porcupine`, `sonic-pi`) at the FIFO or
pipe it into another process:

```
cat /run/prudynt/audio_in.pcm | your-detector --rate 16000 --format s16le
```

Disable the tap by setting `audio.tap_enabled` back to `false`. The FIFO is
removed automatically when Prudynt stops or restarts.

References
----------

- WebM Project
  https://www.webmproject.org/

- Common MIME types
  https://developer.mozilla.org/en-US/docs/Web/HTTP/MIME_types/Common_types

- Ogg Media Types
  https://datatracker.ietf.org/doc/html/rfc5334

- RTP Payload Format for Vorbis Encoded Audio
  https://datatracker.ietf.org/doc/html/rfc5215

- The audio/mpeg Media Type
  https://datatracker.ietf.org/doc/html/rfc3003

- WAVE and AVI Codec Registries
  https://datatracker.ietf.org/doc/html/rfc2361

- The Audio/L16 MIME content type
  https://datatracker.ietf.org/doc/html/rfc2586

- RTP Payload Format for 12-bit DAT Audio and 20- and 24-bit Linear Sampled Audio
  https://datatracker.ietf.org/doc/html/rfc3190
