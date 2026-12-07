# MIA Audio Subsystem

This document defines MIA's local PWM PSG audio state. The programmer-facing
workflow and examples are in [audio-programmer-guide.md](audio-programmer-guide.md).

## Overview

MIA audio is a small software PSG mixed to stereo PWM output. It is intended for
SID-era programmable sound rather than sample playback or FM synthesis.

The first implementation provides:

| Feature | Value |
| --- | ---: |
| Voices | 4 |
| Output | stereo PWM, 10-bit |
| Output sample rate | 48,000 Hz |
| Tick rate (sequencer, envelopes, register writes) | 24,000 Hz |
| Frequency register | unsigned 12.4 fixed-point Hz |
| Waveforms | sine, triangle, saw, pulse, noise, combinable |
| Modulation | hard sync and ring modulation from another voice |
| Filter | one SID-style state-variable filter: low-, band-, high-pass, cutoff in Hz, resonance, per-voice routing |
| Envelope | attack, decay, sustain, release |
| Panning | signed 8-bit, clamped to `-64..63` |
| Master volume | 4-bit, `0..15` (SID `$D418`-style) |
| Per-voice volume | linear 8-bit, `0..255` |

The audio IRQ runs on core 0, once per output sample. Every second interrupt is
also a tick: it applies queued register writes, steps the sequencer and steps
the envelopes; the other interrupts only run the oscillators and the mix. Ticks
are the unit of time a program sees (sequencer durations, the header `RATE`
field), so the output rate can change without changing any data format. The
interrupt and everything it calls run from RAM, never waiting on the flash
cache.

Core 1 only observes indexed RAM writes to the audio block and queues byte
updates for the audio IRQ to consume. This keeps the 6502 bus/action loop cheap
and bounded.

Below about 96 MHz `clk_sys` (2,000 cycles per output sample), audio pauses:
the engine would take most of core 0, and the PWM carrier would become
audible. MIA only runs that slowly for PHI2 below about 72 Hz (single-step
speeds). While paused, `AUDIO_STATUS_ACTIVE` stays set, the sequencer holds its
place, and the outputs idle at mid-scale on a short PWM period, so there is no
click on the way in or out.

## Hardware Pins

The default pin mapping is:

| Signal | Default GPIO | Notes |
| --- | ---: | --- |
| Audio left | 4 | PWM output |
| Audio right | 5 | PWM output |
| Audio IRQ timer | 28 | PWM slice timer only, not driven as audio output |

These defaults can be overridden at build time with `MIA_AUDIO_L_PIN`,
`MIA_AUDIO_R_PIN`, and `MIA_AUDIO_IRQ_PIN`. The IRQ timer pin must map to a PWM
slice that is not used by either audio output pin. GPIO 4 and 5 share one PWM
slice, so the interrupt updates both channels with a single register write.

The outputs are 10-bit PWM with no clock divider: the carrier is `clk_sys /
1024`, about 146 kHz at the normal 150 MHz clock and 250 kHz in fast mode. The
pins run at 2 mA drive with a slow slew rate to soften the edges.

## Output Stage

The Clementina board filters each pin the same way the Picocomputer RP6502
does, then feeds a stereo 3.5 mm jack (tip left, ring right):

```text
GPIO ── 220 Ω ──┬────────┬── 47 µF ──┬── jack
                │        │           │
             100 nF    100 Ω       1.8 kΩ
                │        │           │
               GND      GND         GND
```

- The 220 Ω / 100 Ω divider brings the 3.3 V swing down to about 1 V peak to
  peak (line level) from a source of about 69 Ω, so it drives headphones
  directly.
- The 100 nF capacitor with that 69 Ω is a single pole at about 23 kHz, which
  removes the PWM carrier.
- The 47 µF capacitor blocks DC; the 1.8 kΩ resistor holds the jack side at
  0 V, so plugging in does not pop.

The 48 kHz output rate keeps the sample-rate images of every audible tone
above about 30 kHz, beyond hearing, which is why one pole is enough. There is
no amplifier and no speaker.

## Memory Map

Audio state lives in MIA RAM at `$12000-$1205F`. It is outside the syncable video
region, so audio writes do not dirty video pages.

| Range | Size | Description |
| ---: | ---: | --- |
| `$12000-$1200F` | 16 | Audio header |
| `$12010-$1201F` | 16 | Voice 0 |
| `$12020-$1202F` | 16 | Voice 1 |
| `$12030-$1203F` | 16 | Voice 2 |
| `$12040-$1204F` | 16 | Voice 3 |
| `$12050-$1205F` | 16 | Filter |

### Header

Offsets in this table are relative to `$12000`.

| Offset | Name | Access | Description |
| ---: | --- | --- | --- |
| `$00` | `AUDIO_VERSION` | read | Audio memory layout version. Current value is `3`. Version `2` widened each voice record from 8 to 16 bytes and added `AUDIO_VOLUME` and per-voice `VOLUME`. Version `3` added the filter block, `MOD_SOURCE` and the `SYNC` and `RING` control bits, and made `WAVEFORM` a set of waveform bits. |
| `$01` | `AUDIO_VOLUME` | read/write | Master volume, `0..15`. `0` is silent, `15` is full. Only the low nibble is used. Defaults to `15`. |
| `$02` | `AUDIO_STATUS` | read | Audio status flags. |
| `$03` | `AUDIO_CHANNELS` | read | Number of voices. Current value is `4`. |
| `$04-$05` | `AUDIO_TICK_RATE` | read | Little-endian tick rate: the unit of sequencer `NOTE`/`TIE`/`REST` durations. Current value is `24000`. (Named `AUDIO_SAMPLE_RATE` before the output rate moved to 48 kHz; the value is unchanged.) |
| `$06` | `AUDIO_FLAGS` | read | Bit 0 set means stereo output is available. |
| `$07-$0F` | reserved | reserved | Write zero. |

`AUDIO_STATUS` flags:

| Bit | Name | Meaning |
| ---: | --- | --- |
| 0 | `AUDIO_STATUS_ACTIVE` | Audio IRQ is running. |
| 1 | `AUDIO_STATUS_QUEUE_OVERFLOW` | One or more live register writes overflowed the audio queue. |

The queue overflow flag is also reported as `ERROR_AUDIO_QUEUE_OVERFLOW`.
Enabling or resetting audio clears the overflow status bit.

### Voice Registers

Each voice is 16 bytes. Offsets in this table are relative to the start of a
voice record. Offsets `$0D-$0F` are reserved for future per-voice controls;
write zero.

| Offset | Name | Description |
| ---: | --- | --- |
| `$00` | `FREQ_L` | Low byte of unsigned 12.4 fixed-point frequency in Hz. |
| `$01` | `FREQ_H` | High byte of unsigned 12.4 fixed-point frequency in Hz. |
| `$02` | `PULSE_WIDTH` | Pulse waveform duty threshold, `0..255`. `128` is near 50 percent. |
| `$03` | `ATTACK_DECAY` | High nibble attack rate, low nibble decay rate. |
| `$04` | `SUSTAIN_RELEASE` | High nibble sustain level, low nibble release rate. |
| `$05` | `WAVEFORM` | Waveform bits. |
| `$06` | `PAN` | Signed pan. `-64` left, `0` center, `63` right. |
| `$07` | `CONTROL` | Gate and phase control bits. |
| `$08` | `VOLUME` | Linear per-voice volume, `0..255`. `255` is unity. Defaults to `255`. |
| `$09-$0B` | `SEQ_NOTE_INDEX`/`SEQ_STATUS` | Live background-sequencer status, continuously rewritten by the audio ISR — not a program-writable register. See [audio-sequencer.md](audio-sequencer.md). |
| `$0C` | `MOD_SOURCE` | Bits 0-1: the voice whose oscillator drives this voice's `SYNC` and `RING`. Reset makes it the previous voice: voice 0 follows voice 3, 1 follows 0, 2 follows 1, 3 follows 2. |
| `$0D-$0F` | reserved | Write zero. |

Frequency uses `value = frequency_hz * 16`. For example, A4 at 440 Hz is
`440 * 16 = 7040`, or `$1B80`.

`WAVEFORM` bits:

| Bit | Value | Name | Description |
| ---: | ---: | --- | --- |
| 3 | `$08` | sine | 256-entry sine table. |
| 4 | `$10` | triangle | The SID's triangle. |
| 5 | `$20` | saw | The SID's rising sawtooth. |
| 6 | `$40` | pulse | High while the phase's top byte is `PULSE_WIDTH` or more, as the SID's. |
| 7 | `$80` | noise | The SID's noise: its 23-bit LFSR (bit 22 XOR bit 17 shifted in), clocked 16 times per cycle, its output bits 20, 18, 14, 11, 9, 5, 2 and 0. |

Bits 4-7 sit where the SID's control register has its waveforms, so a SID
program can pass its waveform bits through, and its frequency register's value,
converted to Hz, without scaling it. Set together, waveforms sound the bitwise
AND of their unsigned 8-bit outputs, an approximation of the SID's combined
waveforms (for example `$50` pulse and triangle). `$00` silences the voice, and
so does any value with a reserved bit (0-2) set.

`CONTROL` bits:

| Bit | Name | Meaning |
| ---: | --- | --- |
| 0 | `GATE` | `1` starts attack, `0` starts release. |
| 1 | `RESET_PHASE` | Reset oscillator phase when this byte is written; also reseeds the noise's LFSR to `$7FFFFF`, as the SID's test bit does. |
| 2 | `SYNC` | Hard sync: the phase restarts each time `MOD_SOURCE`'s phase reaches half way (its top bit rises). |
| 3 | `RING` | Ring modulation: the triangle (`$10`) inverts while `MOD_SOURCE`'s phase is in its upper half. |
| 4-7 | reserved | Write zero. |

Every voice's phase steps before any sync is applied, so a voice synced to
another sees that voice's same sample, whatever their order, as on the SID.
The background sequencer's notes and rests change only the gate (and the
phase reset), so `SYNC` and `RING` stay set through a track.

### Filter Registers

Offsets in this table are relative to `$12050`.

| Offset | Name | Description |
| ---: | --- | --- |
| `$00` | `CUTOFF_L` | Low byte of the cutoff frequency in Hz. |
| `$01` | `CUTOFF_H` | High byte. Values above `20000` act as `20000`. |
| `$02` | `RESONANCE` | `0` (Q 0.71, none) to `255` (Q 4). |
| `$03` | `MODE` | Bit 0 low-pass, bit 1 band-pass, bit 2 high-pass. The selected outputs are summed: low-pass and high-pass together are a notch. |
| `$04` | `ROUTE` | Bit `v` sends voice `v` through the filter instead of straight to the mix. |
| `$05-$0F` | reserved | Write zero. |

The filter is one 12 dB/octave state-variable filter in its
topology-preserving form, stable at every cutoff and resonance. It runs on the
left and right sums of the routed voices, after their envelope, `VOLUME` and
`PAN`, and its output joins the other voices in the mix. A routed voice is
silent while `MODE` is `0`, as on the SID. Everything resets to `0`, so nothing
is filtered until a program sets `ROUTE`.

The arithmetic is integer only, the same in the emulator, so both render the
same samples:

```text
g  = tan(pi * cutoff / 48000) in Q16 (a table every 80 Hz, interpolated)
k  = 92682 - 299 * RESONANCE                       (Q16: sqrt(2) down to 0.25)
kg = k + g
d  = $FFFFFFFF / (65536 + k*g/65536 + g*g/65536)
per sample, per channel, with x = input * 4096 and states s1, s2:
  hp = (x - kg*s1/65536 - s2) * d / 65536
  v1 = g*hp/65536;  bp = v1 + s1;  s1 = bp + v1
  v2 = g*bp/65536;  lp = v2 + s2;  s2 = lp + v2
  out = (the selected of lp, bp, hp, summed) / 4096
```

The SID's 11-bit cutoff register maps to about `30 + 5.8 * value` Hz by its data
sheet (real 6581 chips vary), and its 4-bit resonance to roughly
`RESONANCE = 13 * value`.

## Envelope Rates

Attack, decay, and release use 4-bit rate indexes. The timing table follows the
same broad SID-style rate set used by rp6502.

Attack rates:

| Nibble | Approximate time |
| ---: | ---: |
| `$0` | 2 ms |
| `$1` | 8 ms |
| `$2` | 16 ms |
| `$3` | 24 ms |
| `$4` | 38 ms |
| `$5` | 56 ms |
| `$6` | 68 ms |
| `$7` | 80 ms |
| `$8` | 100 ms |
| `$9` | 250 ms |
| `$A` | 500 ms |
| `$B` | 800 ms |
| `$C` | 1000 ms |
| `$D` | 3000 ms |
| `$E` | 5000 ms |
| `$F` | 8000 ms |

Decay and release rates:

| Nibble | Approximate time |
| ---: | ---: |
| `$0` | 6 ms |
| `$1` | 24 ms |
| `$2` | 48 ms |
| `$3` | 72 ms |
| `$4` | 114 ms |
| `$5` | 168 ms |
| `$6` | 204 ms |
| `$7` | 240 ms |
| `$8` | 300 ms |
| `$9` | 750 ms |
| `$A` | 1500 ms |
| `$B` | 2400 ms |
| `$C` | 3000 ms |
| `$D` | 9000 ms |
| `$E` | 15000 ms |
| `$F` | 24000 ms |

Sustain level is a 4-bit linear level where `$0` is silent and `$F` is full.
Attack always rises toward full level, decay falls toward the sustain level, and
release falls toward silence.

## Volume

Two gain stages sit after the envelope:

| Stage | Register | Range | Where it applies |
| --- | --- | ---: | --- |
| Per-voice volume | voice `$08` `VOLUME` | `0..255` linear | Multiplies that voice's post-envelope sample, before panning. |
| Master volume | header `$01` `AUDIO_VOLUME` | `0..15` | Multiplies the summed stereo mix, before the output clamp. |

The full per-voice chain is:

```text
oscillator -> envelope (ADSR) -> VOLUME (0..255) -> PAN -> [filter, if routed] -> mix -> AUDIO_VOLUME (0..15) -> clamp
```

The envelope still governs the note contour, and `SUSTAIN` still sets the held
level. `VOLUME` is an independent trim: unlike `SUSTAIN` it also scales the
attack and decay peaks, so it can make a percussive or plucked voice quiet, do
per-voice fades and tremolo, and balance voices without disturbing their
envelopes. `AUDIO_VOLUME` is the SID `$D418`-style master; `0` mutes all output.
Both default to full and both accept live updates while audio is active.

## Indexes

MIA configures fixed indexes for audio during runtime reset. They sit at
`$E6-$F0`, between the SD/FS indexes (`$E0-$E5`) and the kernel's (`$F1-$FF`),
and deliberately clear of the `$C0-$DF` video OAM sprite indexes.

| Index | Range | Description |
| ---: | ---: | --- |
| `$E6` | `$12000-$1205F` | Whole audio block. |
| `$E7` | `$12010-$1201F` | Voice 0. |
| `$E8` | `$12020-$1202F` | Voice 1. |
| `$E9` | `$12030-$1203F` | Voice 2. |
| `$EA` | `$12040-$1204F` | Voice 3. |
| `$EB` | `$12000-$1200F` | Header. |
| `$EC` | `$12019-$1201B` | Voice 0 sequencer status (`SEQ_NOTE_INDEX`/`SEQ_STATUS`). |
| `$ED` | `$12029-$1202B` | Voice 1 sequencer status. |
| `$EE` | `$12039-$1203B` | Voice 2 sequencer status. |
| `$EF` | `$12049-$1204B` | Voice 3 sequencer status. |
| `$F0` | `$12050-$1205F` | Filter. |

All audio indexes step on reads and writes and wrap within their configured
range. Each voice index now spans the full 16-byte record: a program that writes
only the first nine bytes (`FREQ_L` through `VOLUME`) leaves the index parked
mid-record, so re-select the voice index (or write all 16 bytes) before the next
voice event. `$EC-$EF` exist so `PLAYING`/`CUE` (see
[audio-sequencer.md](audio-sequencer.md)) can poll a voice's sequencer status
without stepping through the rest of its record first.

## Commands

Audio commands use the normal MIA command registers.

| Command | Id | Parameters | Description |
| --- | ---: | --- | --- |
| `AUDIO_ENABLE` | `$60` | none | Synchronize voice state from audio RAM and start the PWM audio IRQ. |
| `AUDIO_STOP` | `$61` | none | Stop the audio IRQ and return PWM outputs to center. Audio RAM is preserved. |
| `AUDIO_RESET` | `$62` | none | Stop audio, clear the audio RAM block, restore defaults, forget every voice's track base, and reset audio indexes. |
| `AUDIO_SEQ_LOAD` | `$63` | voice bitmask | (Re)initialize the background sequencer for each masked voice from its track buffer. See [audio-sequencer.md](audio-sequencer.md). |
| `AUDIO_SEQ_START` | `$64` | voice bitmask | Start/resume the background sequencer for each masked voice. |
| `AUDIO_SEQ_STOP` | `$65` | voice bitmask | Stop the background sequencer for each masked voice, gating it off. |
| `AUDIO_VOICE_TAKE` | `$66` | voice bitmask | Freeze each masked voice's sequencer without silencing it, for direct register control. |
| `AUDIO_VOICE_RELEASE` | `$67` | voice bitmask | Hand each masked voice back to its sequencer, reconciling elapsed time. |

Audio starts stopped after MIA reset. Programs should initialize voice registers
and issue `AUDIO_ENABLE` before playing notes. The five `AUDIO_SEQ_*`/
`AUDIO_VOICE_*` commands drive the background sequencer, documented in full in
[audio-sequencer.md](audio-sequencer.md).

## Live Updates

While audio is active, byte writes through `IDXA_PORT` or `IDXB_PORT` into the
audio block are queued and applied by the audio IRQ. This makes changes audible
on the next audio tick, normally within about 42 microseconds at 24 kHz. This
includes the header `AUDIO_VOLUME` byte, each voice's `VOLUME` and
`MOD_SOURCE` bytes and the filter block.

Bulk DMA copies inside MIA RAM update the bytes but do not generate live audio
queue entries. If a program bulk-copies a prepared audio register block while
audio is stopped, issue `AUDIO_ENABLE` afterward to resynchronize from RAM. If a
program bulk-copies while audio is active, issue `AUDIO_STOP` then
`AUDIO_ENABLE` to resynchronize without clearing the block.

## Terminal Diagnostics

The USB terminal exposes:

| Command | Description |
| --- | --- |
| `status audio` | Detailed audio status and voice register dump. |
| `audio status` | Same as `status audio`. |
| `audio enable` | Start audio from the terminal. |
| `audio stop` | Stop audio from the terminal. |
| `audio reset` | Clear and reset the audio subsystem. |
| `audio meter` | How long the audio interrupt takes, from the Cortex-M33 cycle counter: average and worst case in cycles, and the average as a share of core 0. Then starts a new measurement window, so repeated calls show what is playing now. Enabling audio and changing PHI2 speed also start a new window. Interrupt entry and exit add about two dozen cycles the counter does not see. |
| `audio seq [status\|test\|stop\|take\|give] <voice 0-3>` | Background sequencer diagnostics — see [audio-sequencer.md](audio-sequencer.md). |

