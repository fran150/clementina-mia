# MIA Audio Programmer Guide

This guide describes how a Clementina 6502 program uses MIA's 4-voice stereo
PWM PSG. The exact memory layout is defined in [audio.md](audio.md).

## Mental Model

MIA audio behaves like a small programmable sound chip. Your program writes
voice registers in MIA RAM and toggles a gate bit to start or release notes.
MIA handles oscillator stepping, waveforms, envelopes, panning, mixing, and PWM
output.

Audio is not sample playback. The 6502 does not need to feed audio every frame.
For normal music or sound effects, write a few registers when a note changes.

## Constants

```asm
IDXA_PORT       = $FFE0
IDXA_SELECT     = $FFE1
CMD_PARAM1      = $FFE6
CMD_PARAM2      = $FFE7
CMD_PARAM3      = $FFE8
CMD_TRIGGER     = $FFE9

CMD_AUDIO_ENABLE = $60
CMD_AUDIO_STOP   = $61
CMD_AUDIO_RESET  = $62
CMD_AUDIO_SEQ_LOAD      = $63
CMD_AUDIO_SEQ_START     = $64
CMD_AUDIO_SEQ_STOP      = $65
CMD_AUDIO_VOICE_TAKE    = $66
CMD_AUDIO_VOICE_RELEASE = $67

IIDX_AUDIO_ALL    = $E6
IIDX_AUDIO_CH0    = $E7
IIDX_AUDIO_CH1    = $E8
IIDX_AUDIO_CH2    = $E9
IIDX_AUDIO_CH3    = $EA
IIDX_AUDIO_HEADER = $EB
IIDX_AUDIO_SEQ0   = $EC   ; voice 0 sequencer status (SEQ_NOTE_INDEX/SEQ_STATUS)
IIDX_AUDIO_SEQ1   = $ED   ; voice 1
IIDX_AUDIO_SEQ2   = $EE   ; voice 2
IIDX_AUDIO_SEQ3   = $EF   ; voice 3
IIDX_AUDIO_FILTER = $F0   ; the filter block, $12050-$1205F

AUDIO_WAVE_SINE     = $08       ; WAVEFORM bits: add them to combine
AUDIO_WAVE_TRIANGLE = $10
AUDIO_WAVE_SAW      = $20
AUDIO_WAVE_PULSE    = $40
AUDIO_WAVE_NOISE    = $80

AUDIO_GATE        = %00000001
AUDIO_RESET_PHASE = %00000010
AUDIO_SYNC        = %00000100   ; hard sync to the MOD_SOURCE voice
AUDIO_RING        = %00001000   ; ring-modulate a triangle by MOD_SOURCE

; The filter block (IIDX_AUDIO_FILTER): offsets and MODE bits
AUDIO_FILTER_CUTOFF_L  = $00    ; Hz, 16-bit
AUDIO_FILTER_CUTOFF_H  = $01
AUDIO_FILTER_RESONANCE = $02    ; 0-255
AUDIO_FILTER_MODE      = $03
AUDIO_FILTER_ROUTE     = $04    ; bit v: voice v goes through the filter
AUDIO_FILTER_LOW_PASS  = %001
AUDIO_FILTER_BAND_PASS = %010
AUDIO_FILTER_HIGH_PASS = %100

; Header byte $01 (reach it via IIDX_AUDIO_HEADER, offset 1): master volume
; 0..15, SID $D418-style. 0 mutes all output, 15 is full. Defaults to 15.
AUDIO_MASTER_VOLUME_OFFSET = $01
```

Each voice index points at a 16-byte record (offsets 13..15 reserved, write zero):

| Offset | Register |
| ---: | --- |
| 0 | `FREQ_L` |
| 1 | `FREQ_H` |
| 2 | `PULSE_WIDTH` |
| 3 | `ATTACK_DECAY` |
| 4 | `SUSTAIN_RELEASE` |
| 5 | `WAVEFORM` |
| 6 | `PAN` |
| 7 | `CONTROL` |
| 8 | `VOLUME` (linear 0..255, 255 = unity) |
| 9..11 | live background-sequencer status (read-only from a program's point of view — see [audio-sequencer.md](audio-sequencer.md)) |
| 12 | `MOD_SOURCE` (the voice driving `SYNC` and `RING`; the previous voice after reset) |

## Enabling Audio

Audio starts stopped. Enable it once after setting up any initial voices:

```asm
audio_enable:
    lda #$00
    sta CMD_PARAM1
    sta CMD_PARAM2
    sta CMD_PARAM3
    lda #CMD_AUDIO_ENABLE
    sta CMD_TRIGGER
    rts
```

`AUDIO_ENABLE` synchronizes the live audio engine from the register bytes in MIA
RAM. `AUDIO_STOP` stops the IRQ and preserves the bytes. `AUDIO_RESET` stops
audio and clears the audio block back to defaults. Five more commands
(`AUDIO_SEQ_LOAD`/`AUDIO_SEQ_START`/`AUDIO_SEQ_STOP`/`AUDIO_VOICE_TAKE`/
`AUDIO_VOICE_RELEASE`) drive the background sequencer described in
[audio-sequencer.md](audio-sequencer.md).

## Frequency Values

Frequency is stored as unsigned 12.4 fixed-point Hz:

```text
register_value = round(frequency_hz * 16)
frequency_hz   = register_value / 16
```

Examples:

| Note | Frequency | Register value |
| --- | ---: | ---: |
| C4 | 261.63 Hz | `$105A` |
| E4 | 329.63 Hz | `$149A` |
| G4 | 392.00 Hz | `$1880` |
| A4 | 440.00 Hz | `$1B80` |
| C5 | 523.25 Hz | `$20B4` |

The maximum representable frequency is just under 4096 Hz.

## Playing A Note

This example configures voice 0 for a centered pulse wave A4 and gates it on.

```asm
audio_note_a4:
    lda #IIDX_AUDIO_CH0
    sta IDXA_SELECT

    lda #$80            ; FREQ_L: A4 = $1B80
    sta IDXA_PORT
    lda #$1B            ; FREQ_H
    sta IDXA_PORT

    lda #$80            ; PULSE_WIDTH: near 50 percent
    sta IDXA_PORT

    lda #$24            ; ATTACK_DECAY: attack=2, decay=4
    sta IDXA_PORT
    lda #$C5            ; SUSTAIN_RELEASE: sustain=C, release=5
    sta IDXA_PORT

    lda #AUDIO_WAVE_PULSE
    sta IDXA_PORT

    lda #$00            ; PAN: center
    sta IDXA_PORT

    lda #AUDIO_GATE | AUDIO_RESET_PHASE
    sta IDXA_PORT

    lda #$FF            ; VOLUME: unity (offset 8)
    sta IDXA_PORT
    rts
```

To release the note, write the control byte with gate cleared:

```asm
audio_note_off_ch0:
    lda #IIDX_AUDIO_CH0
    sta IDXA_SELECT

    lda #$80            ; FREQ_L: keep A4 = $1B80
    sta IDXA_PORT
    lda #$1B            ; FREQ_H
    sta IDXA_PORT
    lda #$80            ; PULSE_WIDTH
    sta IDXA_PORT
    lda #$24            ; ATTACK_DECAY
    sta IDXA_PORT
    lda #$C5            ; SUSTAIN_RELEASE
    sta IDXA_PORT
    lda #AUDIO_WAVE_PULSE
    sta IDXA_PORT
    lda #$00            ; PAN
    sta IDXA_PORT
    lda #$00            ; CONTROL: gate cleared -> release
    sta IDXA_PORT
    lda #$FF            ; VOLUME
    sta IDXA_PORT
    rts
```

For a real music engine, it is usually better to keep a small shadow copy of
each voice in 6502 RAM and rewrite the voice record when a note starts or stops.
The record is 16 bytes but only the first nine (`FREQ_L` through `VOLUME`) are
defined, so write those nine and re-select the voice index before the next
event, or write all 16 so the fixed voice index wraps back to the start of the
record after each event. Four voices are 64 bytes of shadow total, so
whole-record writes stay cheap and predictable.

## Envelope Use

`ATTACK_DECAY` and `SUSTAIN_RELEASE` are nibble-packed:

```text
ATTACK_DECAY     = (attack << 4) | decay
SUSTAIN_RELEASE  = (sustain << 4) | release
```

Attack, decay, and release nibbles are rate indexes. Lower values are faster.
Sustain is a level where `$0` is silent and `$F` is full.

Common presets:

| Sound | `ATTACK_DECAY` | `SUSTAIN_RELEASE` | Feel |
| --- | ---: | ---: | --- |
| Pluck | `$03` | `$45` | instant attack, quick decay, medium-low sustain |
| Organ | `$10` | `$F2` | fast attack, full sustain, quick release |
| Pad | `$86` | `$A8` | slow attack, medium sustain, slower release |
| Drum/noise hit | `$01` | `$08` | instant attack, no sustain, short release |

## Waveforms

`WAVEFORM` is a set of bits: `$08` sine, and the SID's `$10` triangle, `$20`
saw, `$40` pulse and `$80` noise, where the SID's control register has them.
They combine: `$50` sounds pulse AND triangle, as the SID's combined
waveforms do (approximately). `$00` is silent, and so is any value with bit 0,
1 or 2 set.

`PULSE_WIDTH` only affects the pulse waveform. The pulse is high from
`PULSE_WIDTH` on, so its duty is `(256 - PULSE_WIDTH) / 256`; `128` is square.

Noise is pitched: it takes 16 new values each cycle, so higher frequencies
sound brighter. A hi-hat or snare wants a high frequency, a rumble a low one.

## Sync and Ring Modulation

Each voice's `MOD_SOURCE` (offset 12) names another voice, the previous one
after reset. With `CONTROL`'s `SYNC` bit the voice's phase restarts whenever
that voice's passes half way: the pitch follows the source while the voice's
own frequency sets a hard, sweepable timbre. With `RING` a triangle inverts
while the source is in the upper half of its cycle, for bell and metallic
tones. Both work like the SID's; to play SID registers on voices 0-2, set
voice 0's `MOD_SOURCE` to 2, voice 1's to 0 and voice 2's to 1.

```asm
        lda #IIDX_AUDIO_CH1
        sta IDXA_SELECT
        ; ... write FREQ_L .. VOLUME as usual, with WAVEFORM = AUDIO_WAVE_SAW
        ; and CONTROL = AUDIO_GATE | AUDIO_SYNC; then offsets 9-11, and:
        lda #0                        ; MOD_SOURCE: voice 0
        sta IDXA_PORT
```

## The Filter

One SID-style filter serves the voices `ROUTE` sends to it: write the filter
block through `IIDX_AUDIO_FILTER`.

```asm
        lda #IIDX_AUDIO_FILTER
        sta IDXA_SELECT
        lda #<1200                    ; CUTOFF: 1200 Hz
        sta IDXA_PORT
        lda #>1200
        sta IDXA_PORT
        lda #160                      ; RESONANCE
        sta IDXA_PORT
        lda #AUDIO_FILTER_LOW_PASS    ; MODE
        sta IDXA_PORT
        lda #%0001                    ; ROUTE: voice 0
        sta IDXA_PORT
```

The index wraps within the 16-byte block, so re-select it (or write all 16
bytes) before the next update. A filter sweep is a stream of `CUTOFF` writes;
the filter recomputes its coefficients on the tick each one lands. A routed
voice is silent while `MODE` is 0.

## Panning

`PAN` is signed:

| Value | Position |
| ---: | --- |
| `$C0` (`-64`) | hard left |
| `$00` | center |
| `$3F` (`63`) | hard right |

Values outside `-64..63` are clamped by MIA.

## Volume

There are two gain stages after the envelope:

- **Per-voice** `VOLUME` (voice offset 8), linear `0..255`, `255` is unity.
  Unlike `SUSTAIN` it scales the attack and decay peaks too, so it can make a
  plucked or percussive voice quiet, fade or tremolo a single voice, and trim
  the mix balance between voices without touching their envelopes.
- **Master** `AUDIO_VOLUME` (header offset 1), `0..15`, SID `$D418`-style. `0`
  mutes all output. Reach it through `IIDX_AUDIO_HEADER` (offset 1).

Both default to full, and both take effect on the next audio tick when written
while audio is active. Leave `SUSTAIN` for the note contour and use `VOLUME` for
level.

## Updating Live Audio

When audio is active, writes through `IDXA_PORT` or `IDXB_PORT` to the audio
block are applied by the audio IRQ on its next tick. Typical latency is one tick
(24 kHz), about 42 microseconds.

Frequency changes are optimized internally. MIA recalculates the oscillator
phase increment when either frequency byte changes, then the IRQ only adds the
cached increment each sample. This is transparent to programs.

If a program uses MIA's DMA-copy command to bulk-copy audio registers, those
bytes are written to RAM but are not queued as live audio writes. Stop and
enable audio after a bulk copy to resynchronize without clearing the block.
For strict sequencing, issue `AUDIO_STOP`, wait for `IRQ_COMMAND` or otherwise
know the command has completed, then issue `AUDIO_ENABLE`.

## Suggested Engine Shape

A simple music driver can keep four 9-byte voice shadows in ordinary 6502 RAM:

1. Build the target voice record in the shadow (offsets 0..8).
2. Select `IIDX_AUDIO_CHn`.
3. Write the nine defined bytes through `IDXA_PORT` (`FREQ_L` .. `VOLUME`).
4. Set `GATE` for note-on, clear `GATE` for note-off.

This costs nine indexed writes per voice event and keeps timing simple. Step 2
also re-parks the index at the start of the record, so writing only nine of the
sixteen bytes each event is fine.

For background music, driving a shadow like this from a 6502 timer IRQ competes
with everything else the program does. [audio-sequencer.md](audio-sequencer.md)
describes an alternative that moves that job into MIA entirely: upload a
pre-resolved event stream per voice once, issue `AUDIO_SEQ_LOAD`/
`AUDIO_SEQ_START`, and MIA's own audio ISR plays it — the 6502 pays nothing
per note once it starts.
