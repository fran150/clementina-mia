#include "audio/audio.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "hardware/clocks.h"
#include "hardware/gpio_mapping.h"
#include "hardware/irq.h"
#include "hardware/pwm.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#include "etc/err.h"
#include "etc/status.h"
#include "irq/irq.h"
#include "mem/indexes.h"
#include "mem/mem.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// The Cortex-M33 cycle counter times the audio interrupt (see mia_audio_print_meter).
#if PICO_RP2350 && !defined(__riscv)
#include "hardware/structs/m33.h"
#define AUDIO_METER 1
#else
#define AUDIO_METER 0
#endif

#define AUDIO_PWM_BITS 10u
#define AUDIO_PWM_CENTER (1u << (AUDIO_PWM_BITS - 1u))
#define AUDIO_QUEUE_SIZE 64u
#define AUDIO_REPLAY_PER_TICK 16u
#define AUDIO_ENV_MAX (256u << 16)

// Below this many clk_sys cycles per output sample the engine would take most
// of core 0, and the PWM carrier (clk_sys / 1024) would fall into the audible
// band. At 48 kHz that is clk_sys under 96 MHz, which MIA only uses for PHI2
// below ~72 Hz (single-step speeds), so audio pauses there.
#define AUDIO_MIN_CYCLES_PER_SAMPLE 2000u
// While paused the outputs idle at mid-scale on a 64-step PWM: the same average
// level as the 1024-step center, so pausing and resuming does not click, with a
// carrier (clk_sys / 64) that stays ultrasonic even on the 12 MHz crystal.
#define AUDIO_PARK_WRAP 63u

_Static_assert(MIA_AUDIO_SAMPLE_RATE % MIA_AUDIO_TICK_RATE == 0,
               "the output rate must be a whole multiple of the tick rate");

#define AUDIO_L_SLICE (pwm_gpio_to_slice_num(MIA_AUDIO_L_PIN))
#define AUDIO_L_CHAN (pwm_gpio_to_channel(MIA_AUDIO_L_PIN))
#define AUDIO_R_SLICE (pwm_gpio_to_slice_num(MIA_AUDIO_R_PIN))
#define AUDIO_R_CHAN (pwm_gpio_to_channel(MIA_AUDIO_R_PIN))
#define AUDIO_IRQ_SLICE (pwm_gpio_to_slice_num(MIA_AUDIO_IRQ_PIN))

// Envelope steps happen once per tick, so the rates are per tick.
#define AUDIO_RATE(ms) ((uint32_t)(((uint64_t)AUDIO_ENV_MAX * 1000u) / ((uint64_t)MIA_AUDIO_TICK_RATE * (ms))))

typedef enum {
    audio_release = 0,
    audio_attack,
    audio_decay,
    audio_sustain,
} audio_adsr_state_t;

typedef struct {
    uint8_t loc;
    uint8_t value;
} audio_queue_entry_t;

typedef struct {
    uint16_t freq_q4;
    uint32_t phase_inc;
    uint8_t pulse_width;
    uint8_t volume;
    uint8_t attack;
    uint8_t decay;
    uint8_t sustain;
    uint8_t release;
    uint8_t waveform;
    int8_t pan;
    uint8_t control;
    uint8_t pan_l;
    uint8_t pan_r;

    uint8_t mod_source;     // MOD_SOURCE: the voice driving SYNC and RING

    audio_adsr_state_t adsr;
    uint32_t vol;
    uint32_t phase;
    uint32_t lfsr;          // the noise's 23-bit shift register
    uint8_t noise8;         // ... and its output byte
} audio_voice_t;

// The filter: a state-variable filter in its topology-preserving form (stable
// at every cutoff), run on the left and right sums of the routed voices. g is
// tan(pi * cutoff / sample rate), kg is the damping k plus g and d is
// 1 / (1 + k g + g^2), all Q16; the states are Q12 samples. Integer only, so the
// emulator (clementina-6502) computes exactly the same samples.
typedef struct {
    uint16_t cutoff;
    uint8_t resonance;
    uint8_t mode;
    uint8_t route;
    uint32_t g;
    uint32_t kg;
    uint32_t d;
    int32_t s1_l, s2_l, s1_r, s2_r;
} audio_filter_t;

#define AUDIO_FILTER_SHIFT 12u
#define AUDIO_FILTER_STEP_HZ 80u
// Q16 sqrt(2): the damping at RESONANCE 0 (Q 0.71); each step takes 299 off,
// down to 16437 (Q 4) at 255.
#define AUDIO_FILTER_K_MAX 92682u
#define AUDIO_FILTER_K_STEP 299u

// tan(pi * fc / 48000) in Q16 for fc = 0, 80, ..., 20000 Hz, interpolated
// between. In RAM, not flash: the audio interrupt reads it.
static const uint32_t __not_in_flash("audio") audio_filter_g[MIA_AUDIO_FILTER_CUTOFF_MAX / AUDIO_FILTER_STEP_HZ + 1u] = {
    0, 343, 686, 1030, 1373, 1716, 2060, 2403, 2747, 3091,
    3435, 3779, 4123, 4468, 4813, 5158, 5503, 5849, 6195, 6541,
    6888, 7235, 7583, 7931, 8279, 8628, 8977, 9327, 9678, 10028,
    10380, 10732, 11085, 11438, 11792, 12146, 12502, 12858, 13214, 13572,
    13930, 14289, 14649, 15010, 15371, 15734, 16097, 16462, 16827, 17193,
    17560, 17929, 18298, 18668, 19040, 19413, 19786, 20162, 20538, 20915,
    21294, 21674, 22055, 22438, 22822, 23208, 23594, 23983, 24373, 24764,
    25157, 25551, 25948, 26345, 26745, 27146, 27549, 27953, 28360, 28768,
    29179, 29591, 30005, 30421, 30839, 31259, 31681, 32106, 32532, 32961,
    33392, 33826, 34261, 34700, 35140, 35583, 36029, 36477, 36928, 37381,
    37837, 38296, 38758, 39222, 39690, 40161, 40634, 41111, 41590, 42073,
    42560, 43049, 43542, 44038, 44538, 45042, 45549, 46059, 46574, 47092,
    47615, 48141, 48671, 49206, 49745, 50288, 50835, 51387, 51943, 52504,
    53070, 53641, 54216, 54797, 55382, 55973, 56569, 57171, 57778, 58390,
    59009, 59633, 60263, 60900, 61542, 62191, 62847, 63509, 64178, 64853,
    65536, 66226, 66923, 67628, 68340, 69061, 69789, 70525, 71270, 72023,
    72785, 73556, 74336, 75125, 75924, 76733, 77551, 78380, 79219, 80069,
    80930, 81802, 82686, 83581, 84489, 85408, 86340, 87286, 88244, 89216,
    90203, 91203, 92218, 93248, 94294, 95355, 96433, 97528, 98640, 99769,
    100917, 102083, 103268, 104473, 105699, 106945, 108213, 109503, 110815, 112151,
    113512, 114897, 116308, 117745, 119210, 120702, 122224, 123776, 125359, 126974,
    128622, 130304, 132021, 133776, 135568, 137399, 139271, 141185, 143143, 145146,
    147196, 149295, 151445, 153647, 155904, 158218, 160591, 163026, 165525, 168091,
    170727, 173436, 176221, 179086, 182033, 185068, 188194, 191415, 194736, 198163,
    201699, 205351, 209126, 213028, 217066, 221246, 225576, 230066, 234724, 239559,
    244584,
};
_Static_assert(MIA_AUDIO_SAMPLE_RATE == 48000u, "audio_filter_g is computed for 48 kHz");

static audio_filter_t audio_filter;

// Background sequencer state, one per voice. See docs/audio-sequencer.md.
// Owned entirely by Core 0 (decoded/applied from inside the audio ISR); the
// command handlers below that mutate it (SEQ_START/STOP, VOICE_TAKE/RELEASE)
// also run on Core 0, via the same FIFO-IRQ command dispatch every other
// audio command already uses, so there is no cross-core sharing to guard.
typedef struct {
    bool running;              // SEQ_START issued, not yet SEQ_STOP'd
    bool taken;                // VOICE_TAKE issued, not yet VOICE_RELEASE'd
    bool catching_up;          // VOICE_RELEASE is silently skipping past elapsed events
    uint32_t track_base;       // this voice's track base, set by AUDIO_SEQ_SET_BASE<voice>
    uint32_t cursor;           // absolute MIA RAM offset of the current event
    uint32_t countdown;        // ticks the current event still holds after the one being played
    uint32_t event_duration;   // full length of the current event in ticks (0 for none yet)
    uint32_t catchup_remaining;// ticks still to silently skip during catch-up
    uint32_t taken_at;         // audio_seq_clock snapshot when VOICE_TAKE was issued
    uint16_t note_index;       // 1-based index of the current NOTE/TIE/REST; 0 = not started
} audio_seq_t;

static uint8_t audio_sine_table[256];
static audio_voice_t audio_voices[MIA_AUDIO_VOICE_COUNT];
static audio_seq_t audio_seq[MIA_AUDIO_VOICE_COUNT];
static uint32_t audio_seq_clock;   // free-running tick counter, internal only - never exposed to BASIC
static uint8_t audio_master_volume = MIA_AUDIO_MASTER_VOLUME_DEFAULT;
static uint8_t audio_subsample;    // output samples into the current tick; 0 = the tick's own sample

// Output registers, resolved once in mia_audio_init so the interrupt writes
// them directly: the SDK's PWM helpers are plain inline functions that a Debug
// build leaves out of line, in flash.
static io_rw_32 *audio_out_cc_l;
static io_rw_32 *audio_out_cc_r;
static uint32_t audio_out_shift_l;
static uint32_t audio_out_shift_r;
static uint32_t audio_irq_mask;

static volatile bool audio_active;
static bool audio_parked;          // clk_sys too slow to run the engine; see AUDIO_MIN_CYCLES_PER_SAMPLE

#if AUDIO_METER
static volatile uint32_t audio_meter_samples;
static volatile uint64_t audio_meter_cycles;
static volatile uint32_t audio_meter_max;
#endif
static volatile bool audio_queue_overflow;
static volatile uint8_t audio_queue_head;
static volatile uint8_t audio_queue_tail;
static volatile audio_queue_entry_t audio_queue[AUDIO_QUEUE_SIZE];

// Bytes of the audio block changed without the bus write hook, by a block copy
// or a file load into MIA RAM: block offsets audio_changed_lo..hi. Both run on
// core 0, the copy's completion interrupt above the audio interrupt, so they
// record the range with interrupts off. The control tick takes the range and
// replays it, AUDIO_REPLAY_PER_TICK bytes at a time, as if the 6502 had
// written each byte.
static volatile bool audio_changed;
static volatile uint8_t audio_changed_lo;
static volatile uint8_t audio_changed_hi;
static bool audio_replaying;
static uint8_t audio_replay_next;
static uint8_t audio_replay_last;

static const uint32_t audio_level_table[16] = {
    0u << 16,
    17u << 16,
    34u << 16,
    51u << 16,
    68u << 16,
    85u << 16,
    102u << 16,
    119u << 16,
    137u << 16,
    154u << 16,
    171u << 16,
    188u << 16,
    205u << 16,
    222u << 16,
    239u << 16,
    256u << 16,
};

static const uint32_t audio_attack_table[16] = {
    AUDIO_RATE(2),
    AUDIO_RATE(8),
    AUDIO_RATE(16),
    AUDIO_RATE(24),
    AUDIO_RATE(38),
    AUDIO_RATE(56),
    AUDIO_RATE(68),
    AUDIO_RATE(80),
    AUDIO_RATE(100),
    AUDIO_RATE(250),
    AUDIO_RATE(500),
    AUDIO_RATE(800),
    AUDIO_RATE(1000),
    AUDIO_RATE(3000),
    AUDIO_RATE(5000),
    AUDIO_RATE(8000),
};

static const uint32_t audio_decay_release_table[16] = {
    AUDIO_RATE(6),
    AUDIO_RATE(24),
    AUDIO_RATE(48),
    AUDIO_RATE(72),
    AUDIO_RATE(114),
    AUDIO_RATE(168),
    AUDIO_RATE(204),
    AUDIO_RATE(240),
    AUDIO_RATE(300),
    AUDIO_RATE(750),
    AUDIO_RATE(1500),
    AUDIO_RATE(2400),
    AUDIO_RATE(3000),
    AUDIO_RATE(9000),
    AUDIO_RATE(15000),
    AUDIO_RATE(24000),
};

static void audio_configure_indexes(void);
static void audio_configure_index(uint8_t index_id, uint32_t start, uint32_t length);
static void audio_sync_from_memory(void);
static void audio_apply_register(uint8_t loc, uint8_t value);
static void audio_set_irq_rate(void);

static uint16_t __not_in_flash_func(audio_read_u16)(uint32_t offset) {
    return (uint16_t)mem[offset] | ((uint16_t)mem[offset + 1u] << 8);
}

static void audio_write_u16(uint32_t offset, uint16_t value) {
    mem[offset] = value & 0xFFu;
    mem[offset + 1u] = value >> 8;
}

#define AUDIO_PHASE_DIVISOR (MIA_AUDIO_SAMPLE_RATE * 16u)
_Static_assert(AUDIO_PHASE_DIVISOR < (1u << 24), "audio_phase_inc's 8-bit long division needs a divisor below 2^24");

// (freq_q4 << 32) / (MIA_AUDIO_SAMPLE_RATE * 16), exactly, as a long division
// eight bits at a time: the remainder stays below 2^24, so every step fits a
// 32-bit hardware divide instead of calling the 64-bit divide in flash.
static uint32_t __not_in_flash_func(audio_phase_inc)(uint16_t freq_q4) {
    uint32_t quotient = 0;
    uint32_t remainder = freq_q4;

    for (int i = 0; i < 4; i++) {
        remainder <<= 8;
        quotient = (quotient << 8) | (remainder / AUDIO_PHASE_DIVISOR);
        remainder %= AUDIO_PHASE_DIVISOR;
    }
    return quotient;
}

// Master volume maps 0..15 to a 0..255 gain (unity at 15), mirroring the SID
// $D418 master level. Applied to the summed stereo mix before the output clamp.
static __force_inline uint16_t audio_master_gain(void) {
    return (uint16_t)(audio_master_volume & MIA_AUDIO_MASTER_VOLUME_MAX) * 17u;
}

static __force_inline uint32_t audio_voice_base(uint8_t voice) {
    return MIA_AUDIO_VOICE_OFFSET(voice);
}

static void __not_in_flash_func(audio_update_pan)(audio_voice_t *voice, int8_t pan) {
    if (pan < -64) {
        pan = -64;
    }
    if (pan > 63) {
        pan = 63;
    }

    voice->pan = pan;
    voice->pan_l = (uint8_t)(64 - pan);
    voice->pan_r = (uint8_t)(64 + pan);
}

static void audio_reset_voice_state(uint8_t voice) {
    audio_voice_t *state = &audio_voices[voice];

    memset(state, 0, sizeof(*state));
    state->pulse_width = 128;
    state->volume = MIA_AUDIO_VOICE_VOLUME_DEFAULT;
    state->adsr = audio_release;
    state->lfsr = 0x7FFFFFu;
    state->mod_source = (uint8_t)((voice + MIA_AUDIO_VOICE_COUNT - 1u) % MIA_AUDIO_VOICE_COUNT);
    audio_update_pan(state, 0);
}

// The filter's coefficients for its cutoff and resonance.
static void __not_in_flash_func(audio_filter_update)(void) {
    uint32_t cutoff = audio_filter.cutoff;
    if (cutoff > MIA_AUDIO_FILTER_CUTOFF_MAX) {
        cutoff = MIA_AUDIO_FILTER_CUTOFF_MAX;
    }
    uint32_t i = cutoff / AUDIO_FILTER_STEP_HZ;
    uint32_t frac = cutoff % AUDIO_FILTER_STEP_HZ;
    uint32_t g = audio_filter_g[i];
    if (frac != 0u) {
        g += (audio_filter_g[i + 1u] - g) * frac / AUDIO_FILTER_STEP_HZ;
    }
    uint32_t k = AUDIO_FILTER_K_MAX - AUDIO_FILTER_K_STEP * audio_filter.resonance;
    uint32_t den = 65536u + (uint32_t)(((uint64_t)k * g) >> 16) + (uint32_t)(((uint64_t)g * g) >> 16);

    audio_filter.g = g;
    audio_filter.kg = k + g;
    audio_filter.d = 0xFFFFFFFFu / den;
}

static void audio_filter_reset_state(void) {
    memset(&audio_filter, 0, sizeof(audio_filter));
    audio_filter_update();
}

// The filter block's registers, from RAM.
static void __not_in_flash_func(audio_filter_sync)(void) {
    audio_filter.cutoff = audio_read_u16(MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_CUTOFF_L);
    audio_filter.resonance = mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_RESONANCE];
    audio_filter.mode = mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_MODE];
    audio_filter.route = mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_ROUTE];
    audio_filter_update();
}

static void __not_in_flash_func(audio_sync_voice_registers)(uint8_t voice) {
    audio_voice_t *state = &audio_voices[voice];
    uint32_t base = audio_voice_base(voice);
    uint16_t freq_q4 = audio_read_u16(base + MIA_AUDIO_VOICE_FREQ_L);
    uint8_t attack_decay = mem[base + MIA_AUDIO_VOICE_ATTACK_DECAY];
    uint8_t sustain_release = mem[base + MIA_AUDIO_VOICE_SUSTAIN_RELEASE];
    uint8_t control = mem[base + MIA_AUDIO_VOICE_CONTROL];
    bool old_gate = (state->control & MIA_AUDIO_CONTROL_GATE) != 0;
    bool new_gate = (control & MIA_AUDIO_CONTROL_GATE) != 0;

    state->freq_q4 = freq_q4;
    state->phase_inc = audio_phase_inc(freq_q4);
    state->pulse_width = mem[base + MIA_AUDIO_VOICE_PULSE_WIDTH];
    state->volume = mem[base + MIA_AUDIO_VOICE_VOLUME];
    state->attack = attack_decay >> 4;
    state->decay = attack_decay & 0x0Fu;
    state->sustain = sustain_release >> 4;
    state->release = sustain_release & 0x0Fu;
    state->waveform = mem[base + MIA_AUDIO_VOICE_WAVEFORM];
    state->mod_source = mem[base + MIA_AUDIO_VOICE_MOD_SOURCE] & (MIA_AUDIO_VOICE_COUNT - 1u);
    audio_update_pan(state, (int8_t)mem[base + MIA_AUDIO_VOICE_PAN]);

    if (control & MIA_AUDIO_CONTROL_RESET_PHASE) {
        state->phase = 0;
        state->lfsr = 0x7FFFFFu;
    }

    if (!old_gate && new_gate) {
        state->adsr = audio_attack;
        state->vol = 0;
    } else if (old_gate && !new_gate) {
        state->adsr = audio_release;
    }

    state->control = control;
}

static void __not_in_flash_func(audio_sync_from_memory)(void) {
    audio_master_volume = mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_VOLUME];
    for (uint8_t voice = 0; voice < MIA_AUDIO_VOICE_COUNT; voice++) {
        audio_sync_voice_registers(voice);
    }
    audio_filter_sync();
}

static void __not_in_flash_func(audio_update_frequency)(uint8_t voice) {
    uint32_t base = audio_voice_base(voice);
    audio_voices[voice].freq_q4 = audio_read_u16(base + MIA_AUDIO_VOICE_FREQ_L);
    audio_voices[voice].phase_inc = audio_phase_inc(audio_voices[voice].freq_q4);
}

static void __not_in_flash_func(audio_apply_register)(uint8_t loc, uint8_t value) {
    if (loc == MIA_AUDIO_HEADER_VOLUME) {
        audio_master_volume = value;
        return;
    }

    if (loc >= MIA_AUDIO_FILTER_OFFSET - MIA_AUDIO_STATE_OFFSET) {
        switch (loc - (MIA_AUDIO_FILTER_OFFSET - MIA_AUDIO_STATE_OFFSET)) {
            case MIA_AUDIO_FILTER_CUTOFF_L:
            case MIA_AUDIO_FILTER_CUTOFF_H:
                audio_filter.cutoff = audio_read_u16(MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_CUTOFF_L);
                audio_filter_update();
                break;
            case MIA_AUDIO_FILTER_RESONANCE:
                audio_filter.resonance = value;
                audio_filter_update();
                break;
            case MIA_AUDIO_FILTER_MODE:
                audio_filter.mode = value;
                break;
            case MIA_AUDIO_FILTER_ROUTE:
                audio_filter.route = value;
                break;
            default:
                break;
        }
        return;
    }

    if (loc < MIA_AUDIO_HEADER_SIZE ||
        loc >= MIA_AUDIO_HEADER_SIZE + MIA_AUDIO_VOICE_COUNT * MIA_AUDIO_VOICE_SIZE) {
        return;
    }

    uint8_t rel = loc - MIA_AUDIO_HEADER_SIZE;
    uint8_t voice = rel / MIA_AUDIO_VOICE_SIZE;
    uint8_t field = rel % MIA_AUDIO_VOICE_SIZE;

    if (voice >= MIA_AUDIO_VOICE_COUNT) {
        return;
    }

    audio_voice_t *state = &audio_voices[voice];

    switch (field) {
        case MIA_AUDIO_VOICE_FREQ_L:
        case MIA_AUDIO_VOICE_FREQ_H:
            audio_update_frequency(voice);
            break;
        case MIA_AUDIO_VOICE_PULSE_WIDTH:
            state->pulse_width = value;
            break;
        case MIA_AUDIO_VOICE_VOLUME:
            state->volume = value;
            break;
        case MIA_AUDIO_VOICE_ATTACK_DECAY:
            state->attack = value >> 4;
            state->decay = value & 0x0Fu;
            break;
        case MIA_AUDIO_VOICE_SUSTAIN_RELEASE:
            state->sustain = value >> 4;
            state->release = value & 0x0Fu;
            break;
        case MIA_AUDIO_VOICE_WAVEFORM:
            state->waveform = value;
            break;
        case MIA_AUDIO_VOICE_MOD_SOURCE:
            state->mod_source = value & (MIA_AUDIO_VOICE_COUNT - 1u);
            break;
        case MIA_AUDIO_VOICE_PAN:
            audio_update_pan(state, (int8_t)value);
            break;
        case MIA_AUDIO_VOICE_CONTROL: {
            bool old_gate = (state->control & MIA_AUDIO_CONTROL_GATE) != 0;
            bool new_gate = (value & MIA_AUDIO_CONTROL_GATE) != 0;

            if (value & MIA_AUDIO_CONTROL_RESET_PHASE) {
                state->phase = 0;
                state->lfsr = 0x7FFFFFu;
            }
            if (!old_gate && new_gate) {
                state->adsr = audio_attack;
                state->vol = 0;
            } else if (old_gate && !new_gate) {
                state->adsr = audio_release;
            }
            state->control = value;
            break;
        }
        default:
            break;
    }
}

static __force_inline void audio_drain_queue(uint8_t max_work) {
    if (audio_queue_overflow) {
        audio_sync_from_memory();
        audio_queue_tail = audio_queue_head;
        audio_queue_overflow = false;
        mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_STATUS] |= MIA_AUDIO_STATUS_QUEUE_OVERFLOW;
        return;
    }

    while (max_work-- && audio_queue_tail != audio_queue_head) {
        uint8_t tail = audio_queue_tail;
        audio_queue_entry_t entry = audio_queue[tail];
        audio_queue_tail = (tail + 1u) & (AUDIO_QUEUE_SIZE - 1u);
        audio_apply_register(entry.loc, entry.value);
    }
}

// Replays the block bytes mia_audio_ram_changed recorded, reading each from RAM
// as it goes, so a later bus write to the same byte is not undone.
static __force_inline void audio_replay_changed(uint8_t max_work) {
    if (!audio_replaying && audio_changed) {
        uint32_t save = save_and_disable_interrupts();
        audio_replay_next = audio_changed_lo;
        audio_replay_last = audio_changed_hi;
        audio_changed = false;
        restore_interrupts(save);
        audio_replaying = true;
    }
    while (audio_replaying && max_work--) {
        uint8_t loc = audio_replay_next;
        audio_apply_register(loc, mem[MIA_AUDIO_STATE_OFFSET + loc]);
        if (loc == audio_replay_last) {
            audio_replaying = false;
        } else {
            audio_replay_next = loc + 1u;
        }
    }
}

static __force_inline void audio_update_envelope(audio_voice_t *voice) {
    uint32_t sustain_target = audio_level_table[voice->sustain];

    switch (voice->adsr) {
        case audio_attack:
            voice->vol += audio_attack_table[voice->attack];
            if (voice->vol >= AUDIO_ENV_MAX) {
                voice->vol = AUDIO_ENV_MAX;
                voice->adsr = audio_decay;
            }
            break;
        case audio_decay:
            if (voice->vol <= sustain_target) {
                voice->vol = sustain_target;
                voice->adsr = audio_sustain;
            } else {
                uint32_t rate = audio_decay_release_table[voice->decay];
                if (voice->vol <= sustain_target + rate) {
                    voice->vol = sustain_target;
                    voice->adsr = audio_sustain;
                } else {
                    voice->vol -= rate;
                }
            }
            break;
        case audio_sustain:
            voice->vol = sustain_target;
            break;
        case audio_release:
        default: {
            uint32_t rate = audio_decay_release_table[voice->release];
            if (voice->vol <= rate) {
                voice->vol = 0;
            } else {
                voice->vol -= rate;
            }
            break;
        }
    }
}

// One step of the noise's shift register (bit 22 XOR bit 17 in at
// the bottom), and its output byte: bits 20, 18, 14, 11, 9, 5, 2 and 0, as the
// SID's eight noise output bits.
static __force_inline void audio_clock_lfsr(audio_voice_t *voice) {
    uint32_t r = voice->lfsr;
    r = ((r << 1) | (((r >> 22) ^ (r >> 17)) & 1u)) & 0x7FFFFFu;
    voice->lfsr = r;
    voice->noise8 = (uint8_t)(((r >> 13) & 0x80u) | ((r >> 12) & 0x40u) | ((r >> 9) & 0x20u) |
                              ((r >> 7) & 0x10u) | ((r >> 6) & 0x08u) | ((r >> 3) & 0x04u) |
                              ((r >> 1) & 0x02u) | (r & 0x01u));
}

// A voice's sample at its current phase: each selected waveform as an
// unsigned byte, ANDed, then centred. source_phase is its MOD_SOURCE's (for
// RING).
static __force_inline int8_t audio_next_sample(audio_voice_t *voice, uint32_t source_phase) {
    uint8_t phase = voice->phase >> 24;
    uint8_t waveform = voice->waveform;

    if (waveform == 0 || (waveform & MIA_AUDIO_WAVEFORM_RESERVED)) {
        return 0;
    }
    uint8_t out = 0xFFu;
    if (waveform & MIA_AUDIO_WAVE_SINE) {
        out &= audio_sine_table[phase];
    }
    if (waveform & MIA_AUDIO_WAVE_TRIANGLE) {
        bool ring = (voice->control & MIA_AUDIO_CONTROL_RING) != 0;
        uint8_t msb = ring ? (uint8_t)(phase ^ (source_phase >> 24)) : phase;
        out &= (uint8_t)(((msb & 0x80u) ? (uint8_t)~phase : phase) << 1);
    }
    if (waveform & MIA_AUDIO_WAVE_SAW) {
        out &= phase;
    }
    if (waveform & MIA_AUDIO_WAVE_PULSE) {
        out &= phase >= voice->pulse_width ? 0xFFu : 0x00u;
    }
    if (waveform & MIA_AUDIO_WAVE_NOISE) {
        out &= voice->noise8;
    }
    return (int8_t)((int16_t)out - 128);
}

// One sample of the filter on one channel: in is the routed voices' sum, the
// result the selected outputs' sum.
static __force_inline int32_t audio_filter_run(int32_t *s1, int32_t *s2, int32_t in) {
    int32_t x = in * (1 << AUDIO_FILTER_SHIFT);
    int32_t feedback = x - (int32_t)(((int64_t)audio_filter.kg * *s1) >> 16) - *s2;
    int32_t hp = (int32_t)(((int64_t)feedback * audio_filter.d) >> 16);
    int32_t v1 = (int32_t)(((int64_t)audio_filter.g * hp) >> 16);
    int32_t bp = v1 + *s1;
    *s1 = bp + v1;
    int32_t v2 = (int32_t)(((int64_t)audio_filter.g * bp) >> 16);
    int32_t lp = v2 + *s2;
    *s2 = lp + v2;

    int32_t out = 0;
    if (audio_filter.mode & MIA_AUDIO_FILTER_MODE_LOW_PASS) {
        out += lp;
    }
    if (audio_filter.mode & MIA_AUDIO_FILTER_MODE_BAND_PASS) {
        out += bp;
    }
    if (audio_filter.mode & MIA_AUDIO_FILTER_MODE_HIGH_PASS) {
        out += hp;
    }
    return out >> AUDIO_FILTER_SHIFT;
}

/**************************************************************************************************
 * Background sequencer (TRACK/BAND/VTAKE/VGIVE at the BASIC layer)
 *
 * See docs/audio-sequencer.md for the full contract. Decoding runs inside
 * this same audio ISR, once per voice per tick, right before the envelope and
 * oscillator pass - the same point live register writes are already drained. Every register change an event makes goes through
 * audio_seq_write_reg(), which mirrors mem[] and calls audio_apply_register()
 * so gate-edge detection, frequency recompute, and pan recompute are never
 * reimplemented here.
 **************************************************************************************************/

static void __not_in_flash_func(audio_seq_write_reg)(uint8_t voice, uint8_t field, uint8_t value) {
    uint32_t base = audio_voice_base(voice);
    mem[base + field] = value;
    audio_apply_register((uint8_t)(base + field - MIA_AUDIO_STATE_OFFSET), value);
}

// A filter-block write from a track: mirrored in mem[] and applied like a
// program's.
static void __not_in_flash_func(audio_seq_write_filter)(uint8_t field, uint8_t value) {
    mem[MIA_AUDIO_FILTER_OFFSET + field] = value;
    audio_apply_register((uint8_t)(MIA_AUDIO_FILTER_OFFSET - MIA_AUDIO_STATE_OFFSET + field), value);
}

// The sequencer plays the gate (and restarts the phase with it); SYNC and RING
// stay as the program set them.
static void __not_in_flash_func(audio_seq_gate)(uint8_t voice, bool on) {
    uint8_t keep = audio_voices[voice].control & (MIA_AUDIO_CONTROL_SYNC | MIA_AUDIO_CONTROL_RING);
    audio_seq_write_reg(voice, MIA_AUDIO_VOICE_CONTROL,
                         keep | (on ? (MIA_AUDIO_CONTROL_GATE | MIA_AUDIO_CONTROL_RESET_PHASE) : 0));
}

static void __not_in_flash_func(audio_seq_apply_freq)(uint8_t voice, uint32_t cursor) {
    audio_seq_write_reg(voice, MIA_AUDIO_VOICE_FREQ_L, mem[cursor + 1]);
    audio_seq_write_reg(voice, MIA_AUDIO_VOICE_FREQ_H, mem[cursor + 2]);
}

// A NOTE always starts a new note. The envelope only restarts on the gate's
// rising edge, so the gate drops first: a NOTE straight after a NOTE still
// gets its own attack. Continuing the sounding note is TIE's job.
static void __not_in_flash_func(audio_seq_apply_note)(uint8_t voice, uint32_t cursor) {
    audio_seq_apply_freq(voice, cursor);
    audio_seq_gate(voice, false);
    audio_seq_gate(voice, true);
}

// Applies the timed event (NOTE, TIE or REST) at cursor as the current event.
// A TIE continues the sounding note only while the gate is up; with the voice
// released there is nothing to continue, so it starts a new note. Resuming
// from catch-up passes resume = true: the note a TIE continues was skipped,
// so it starts a new note then too.
static void __not_in_flash_func(audio_seq_apply_timed)(uint8_t voice, uint32_t cursor, uint8_t op, bool resume) {
    bool gated = (audio_voices[voice].control & MIA_AUDIO_CONTROL_GATE) != 0;

    if (op == MIA_SEQ_OP_TIE && gated && !resume) {
        audio_seq_apply_freq(voice, cursor);
    } else if (op == MIA_SEQ_OP_NOTE || op == MIA_SEQ_OP_TIE) {
        audio_seq_apply_note(voice, cursor);
    } else {
        audio_seq_gate(voice, false);
    }
}

static void __not_in_flash_func(audio_seq_apply_config_op)(uint8_t voice, uint32_t cursor, uint8_t op) {
    switch (op) {
        case MIA_SEQ_OP_SET_WAVE:
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_WAVEFORM, mem[cursor + 1]);
            break;
        case MIA_SEQ_OP_SET_ADSR:
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_ATTACK_DECAY, mem[cursor + 1]);
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_SUSTAIN_RELEASE, mem[cursor + 2]);
            break;
        case MIA_SEQ_OP_SET_PAN:
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_PAN, mem[cursor + 1]);
            break;
        case MIA_SEQ_OP_SET_VOL:
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_VOLUME, mem[cursor + 1]);
            break;
        case MIA_SEQ_OP_SET_PULSE:
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_PULSE_WIDTH, mem[cursor + 1]);
            break;
        case MIA_SEQ_OP_SET_MOD: {
            uint8_t flags = mem[cursor + 1];
            uint8_t route = mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_ROUTE];
            uint8_t bit = (uint8_t)(1u << voice);
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_MOD_SOURCE, mem[cursor + 2] & 0x03u);
            // The gate stays as it is, and without RESET_PHASE nothing restarts.
            audio_seq_write_reg(voice, MIA_AUDIO_VOICE_CONTROL,
                                (uint8_t)((audio_voices[voice].control & MIA_AUDIO_CONTROL_GATE) |
                                          (flags & (MIA_AUDIO_CONTROL_SYNC | MIA_AUDIO_CONTROL_RING))));
            audio_seq_write_filter(MIA_AUDIO_FILTER_ROUTE,
                                   (uint8_t)((flags & MIA_SEQ_MOD_FILTER) ? (route | bit) : (route & ~bit)));
            break;
        }
        case MIA_SEQ_OP_SET_FILTER:
            audio_seq_write_filter(MIA_AUDIO_FILTER_CUTOFF_L, mem[cursor + 1]);
            audio_seq_write_filter(MIA_AUDIO_FILTER_CUTOFF_H, mem[cursor + 2]);
            audio_seq_write_filter(MIA_AUDIO_FILTER_RESONANCE, mem[cursor + 3]);
            audio_seq_write_filter(MIA_AUDIO_FILTER_MODE, mem[cursor + 4]);
            break;
        default:
            break;
    }
}

// Returns the number of bytes the opcode at [cursor] occupies, opcode byte
// included, or 0 for END/unrecognized so callers can detect the stop
// condition without a second switch.
static uint8_t __not_in_flash_func(audio_seq_record_size)(uint8_t op) {
    switch (op) {
        case MIA_SEQ_OP_NOTE:      return 6u;  // op + freq_l + freq_h + dur(3)
        case MIA_SEQ_OP_REST:      return 4u;  // op + dur(3)
        case MIA_SEQ_OP_SET_WAVE:  return 2u;
        case MIA_SEQ_OP_SET_ADSR:  return 3u;
        case MIA_SEQ_OP_SET_PAN:   return 2u;
        case MIA_SEQ_OP_SET_VOL:   return 2u;
        case MIA_SEQ_OP_SET_PULSE: return 2u;
        case MIA_SEQ_OP_JUMP:      return 4u; // op + offset(3)
        case MIA_SEQ_OP_TIE:       return 6u;  // op + freq_l + freq_h + dur(3)
        case MIA_SEQ_OP_SET_MOD:   return 3u;  // op + flags + source
        case MIA_SEQ_OP_SET_FILTER: return 5u; // op + cutoff(2) + resonance + mode
        default:                   return 0u;
    }
}

static uint32_t __not_in_flash_func(audio_seq_read_duration24)(uint32_t offset) {
    return (uint32_t)mem[offset] | ((uint32_t)mem[offset + 1] << 8) | ((uint32_t)mem[offset + 2] << 16);
}

// NOTE, TIE and REST are the timed events: they consume time and advance the
// note index. Everything else is zero-duration.
static __force_inline bool audio_seq_is_timed(uint8_t op) {
    return op == MIA_SEQ_OP_NOTE || op == MIA_SEQ_OP_TIE || op == MIA_SEQ_OP_REST;
}

// A timed event lasts exactly dur ticks, counting the tick that decodes it, so
// the next event decodes dur ticks later. dur = 0 still takes that one tick.
// NOTE and TIE carry dur after their two frequency bytes, REST right after
// the opcode.
static __force_inline uint32_t audio_seq_event_ticks(uint32_t cursor, uint8_t op) {
    uint32_t dur = audio_seq_read_duration24(cursor + (op == MIA_SEQ_OP_REST ? 1u : 3u));
    return dur ? dur : 1u;
}

// audio_seq_jump_target: resolves a JUMP's 3-byte signed offset (stored at
// cursor+1) into an absolute cursor, relative to the address right after
// this 4-byte record. A malformed offset that lands outside MIA RAM is
// caught by the ordinary cursor >= MIA_RAM_SIZE check on the next iteration,
// same as any other corrupt cursor.
static uint32_t __not_in_flash_func(audio_seq_jump_target)(uint32_t cursor) {
    uint32_t raw = audio_seq_read_duration24(cursor + 1);
    int32_t offset = (int32_t)(raw << 8) >> 8; // sign-extend bit 23 into 32 bits
    return (uint32_t)((int32_t)(cursor + 4u) + offset);
}

static __force_inline void audio_seq_write_status(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];
    uint32_t base = audio_voice_base(voice);

    mem[base + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_L] = (uint8_t)(seq->note_index & 0xFFu);
    mem[base + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_H] = (uint8_t)(seq->note_index >> 8);
    mem[base + MIA_AUDIO_VOICE_SEQ_STATUS] =
        (uint8_t)((seq->running ? MIA_AUDIO_SEQ_STATUS_RUNNING : 0u) |
                  (seq->taken ? MIA_AUDIO_SEQ_STATUS_TAKEN : 0u));
}

static void __not_in_flash_func(audio_seq_finish_track)(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];
    seq->running = false;
    seq->catching_up = false;
    audio_seq_gate(voice, false);
    mia_irq_set_flag(IRQ_AUDIO_SEQ_DONE);
}

// Decodes and applies config/JUMP opcodes at the current cursor, live, until
// a timed event (NOTE, TIE or REST) becomes the new current (audible) event,
// or END/an unrecognized byte/running off the top of RAM stops the track. Used
// for normal playback, once the previous event's countdown hits zero.
//
// Bounded by MIA_SEQ_DECODE_BUDGET: JUMP and the SET_* opcodes are all
// zero-duration and loop straight back to the top of this decode without
// returning, so a track whose jumps cycle with no NOTE/TIE/REST/END in between
// would otherwise spin this call forever - fail-safe, silent, exactly like
// running into an unrecognized opcode byte.
static void __not_in_flash_func(audio_seq_advance)(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];
    uint8_t budget = MIA_SEQ_DECODE_BUDGET;

    while (true) {
        if (seq->cursor >= MIA_RAM_SIZE) {
            audio_seq_finish_track(voice);
            return;
        }

        uint8_t op = mem[seq->cursor];
        uint8_t size = audio_seq_record_size(op);

        if (size == 0) {
            audio_seq_finish_track(voice);
            return;
        }

        if (audio_seq_is_timed(op)) {
            uint32_t ticks = audio_seq_event_ticks(seq->cursor, op);
            audio_seq_apply_timed(voice, seq->cursor, op, false);
            seq->note_index++;
            seq->event_duration = ticks;
            seq->countdown = ticks - 1u;
            seq->cursor += size;
            return;
        }

        if (op == MIA_SEQ_OP_JUMP) {
            seq->cursor = audio_seq_jump_target(seq->cursor);
        } else {
            audio_seq_apply_config_op(voice, seq->cursor, op);
            seq->cursor += size;
        }

        if (budget-- == 0) {
            audio_seq_finish_track(voice);
            return;
        }
    }
}

// Silently walks forward through events that are entirely in the past,
// bounded to MIA_SEQ_CATCHUP_BUDGET per audio tick so a long VOICE_TAKE
// resolves over a few extra ticks instead of doing unbounded work in one
// sample. Stops and resumes live, in full, on the first event that isn't
// fully covered by the remaining catch-up budget - see docs/audio-sequencer.md.
// This same per-iteration budget also bounds a cyclical run of JUMPs/config
// ops, the same way MIA_SEQ_DECODE_BUDGET does in audio_seq_advance.
static void __not_in_flash_func(audio_seq_catchup_step)(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];
    uint8_t budget = MIA_SEQ_CATCHUP_BUDGET;

    while (budget-- && seq->catching_up) {
        if (seq->cursor >= MIA_RAM_SIZE) {
            audio_seq_finish_track(voice);
            return;
        }

        uint8_t op = mem[seq->cursor];
        uint8_t size = audio_seq_record_size(op);

        if (size == 0) {
            audio_seq_finish_track(voice);
            return;
        }

        if (op == MIA_SEQ_OP_JUMP) {
            seq->cursor = audio_seq_jump_target(seq->cursor);
            continue;
        }

        if (audio_seq_is_timed(op)) {
            uint32_t ticks = audio_seq_event_ticks(seq->cursor, op);

            if (ticks <= seq->catchup_remaining) {
                // Fully in the past: skip it silently, no register writes.
                seq->catchup_remaining -= ticks;
                seq->note_index++;
                seq->cursor += size;
                continue;
            }

            // Not fully elapsed: this is the event to resume on, live, in full.
            seq->catching_up = false;
            audio_seq_apply_timed(voice, seq->cursor, op, true);
            seq->note_index++;
            seq->event_duration = ticks;
            seq->countdown = ticks - 1u;
            seq->cursor += size;
            return;
        }

        // Zero-duration config op crossed while skipping: it's still part of
        // the track's authored state, apply it, then keep scanning.
        audio_seq_apply_config_op(voice, seq->cursor, op);
        seq->cursor += size;
    }
}

static __force_inline void audio_seq_step(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];

    if (seq->running && !seq->taken) {
        if (seq->catching_up) {
            audio_seq_catchup_step(voice);
        } else if (seq->countdown > 0) {
            seq->countdown--;
        } else {
            audio_seq_advance(voice);
        }
    }

    audio_seq_write_status(voice);
}

static void audio_seq_reset_voice(uint8_t voice) {
    memset(&audio_seq[voice], 0, sizeof(audio_seq[voice]));
    audio_seq[voice].track_base = MIA_SEQ_NO_BASE;
    audio_seq_write_status(voice);
}

// mia_audio_seq_set_base: stores this voice's track base only. Does not
// itself move cursor/note_index - follow with mia_audio_seq_load_track() to
// (re)start decoding from the new base.
void mia_audio_seq_set_base(uint8_t voice, uint32_t base) {
    if (voice >= MIA_AUDIO_VOICE_COUNT) {
        return;
    }

    audio_seq[voice].track_base = base;
}

void mia_audio_seq_load_track(uint8_t voice) {
    if (voice >= MIA_AUDIO_VOICE_COUNT) {
        return;
    }

    audio_seq_t *seq = &audio_seq[voice];
    uint32_t base = seq->track_base;

    memset(seq, 0, sizeof(*seq));
    seq->track_base = base;
    seq->cursor = base;

    audio_seq_write_status(voice);
}

static void audio_seq_start_one(uint8_t voice) {
    // A voice no program has given a track stays stopped - no gate-off and
    // no IRQ_AUDIO_SEQ_DONE, exactly as if it weren't in the mask.
    if (audio_seq[voice].track_base == MIA_SEQ_NO_BASE) {
        return;
    }

    audio_seq[voice].running = true;
    audio_seq[voice].taken = false;
    audio_seq[voice].catching_up = false;
}

void mia_audio_seq_start(uint8_t voice_mask) {
    for (uint8_t v = 0; v < MIA_AUDIO_VOICE_COUNT; v++) {
        if (voice_mask & (1u << v)) {
            audio_seq_start_one(v);
        }
    }
}

void mia_audio_seq_stop(uint8_t voice_mask) {
    for (uint8_t v = 0; v < MIA_AUDIO_VOICE_COUNT; v++) {
        if (voice_mask & (1u << v)) {
            audio_seq[v].running = false;
            audio_seq[v].taken = false;
            audio_seq[v].catching_up = false;
            audio_seq_gate(v, false);
            audio_seq_write_status(v);
        }
    }
}

void mia_audio_voice_take(uint8_t voice_mask) {
    for (uint8_t v = 0; v < MIA_AUDIO_VOICE_COUNT; v++) {
        if (voice_mask & (1u << v)) {
            audio_seq[v].taken = true;
            audio_seq[v].taken_at = audio_seq_clock;
            audio_seq_write_status(v);
        }
    }
}

// See docs/audio-sequencer.md, "Catch-up (VOICE_RELEASE reconciliation)" for
// the derivation: already_spent credits however far into the current event
// this voice was when taken, so a short TAKE resumes the same event without
// retriggering it, and a long one skips forward by exactly the real elapsed
// time - not just the time since VOICE_TAKE.
static void audio_seq_release_one(uint8_t voice) {
    audio_seq_t *seq = &audio_seq[voice];

    if (!seq->taken) {
        return;
    }
    seq->taken = false;

    if (!seq->running) {
        audio_seq_write_status(voice);
        return;
    }

    uint32_t elapsed_since_take = audio_seq_clock - seq->taken_at;
    uint32_t already_spent = seq->event_duration - seq->countdown;
    uint32_t total_elapsed = already_spent + elapsed_since_take;

    if (total_elapsed < seq->event_duration) {
        // Real time hasn't reached this event's natural end yet: resume the
        // same event mid-flight, no retrigger.
        seq->countdown = seq->event_duration - total_elapsed;
    } else {
        // This event is over: the next audio tick's catch-up scan walks
        // forward from here using the leftover budget.
        seq->catching_up = true;
        seq->catchup_remaining = total_elapsed - seq->event_duration;
    }

    audio_seq_write_status(voice);
}

void mia_audio_voice_release(uint8_t voice_mask) {
    for (uint8_t v = 0; v < MIA_AUDIO_VOICE_COUNT; v++) {
        if (voice_mask & (1u << v)) {
            audio_seq_release_one(v);
        }
    }
}

void mia_audio_seq_write_test_track(uint8_t voice, uint32_t base) {
    if (voice >= MIA_AUDIO_VOICE_COUNT) {
        return;
    }

    // attack=0/decay=3/sustain=F/release=5, then C4/E4/G4 at ~440 Hz's
    // neighbors (6000 ticks/~0.25s each), then JUMP -25 back to offset 0
    // (the SET_ADSR) to loop the whole body forever. -25 as a signed 24-bit
    // little-endian offset is 0xFFFFE7 (0xE7, 0xFF, 0xFF).
    static const uint8_t kTestTrack[] = {
        MIA_SEQ_OP_SET_ADSR, 0x03, 0xF5,
        MIA_SEQ_OP_NOTE, 0x5A, 0x10, 0x70, 0x17, 0x00,   // C4
        MIA_SEQ_OP_NOTE, 0x9A, 0x14, 0x70, 0x17, 0x00,   // E4
        MIA_SEQ_OP_NOTE, 0x80, 0x18, 0x70, 0x17, 0x00,   // G4
        MIA_SEQ_OP_JUMP, 0xE7, 0xFF, 0xFF,
    };

    if (base > MIA_RAM_SIZE - sizeof(kTestTrack)) {
        return;
    }
    for (size_t i = 0; i < sizeof(kTestTrack); i++) {
        mem[base + i] = kTestTrack[i];
    }
    mia_audio_seq_set_base(voice, base);
}

void mia_audio_seq_print_status(void) {
    printf("Sequencer:\n");
    for (uint8_t v = 0; v < MIA_AUDIO_VOICE_COUNT; v++) {
        audio_seq_t *seq = &audio_seq[v];
        if (seq->track_base == MIA_SEQ_NO_BASE) {
            printf("  ch%u: no track\n", v);
            continue;
        }
        printf("  ch%u: %s%s%s  note:%u  base:$%05X  cursor:$%05X  countdown:%u\n",
               v,
               seq->running ? "running" : "stopped",
               seq->taken ? " taken" : "",
               seq->catching_up ? " catching-up" : "",
               (unsigned)seq->note_index,
               (unsigned)seq->track_base,
               (unsigned)seq->cursor,
               (unsigned)seq->countdown);
    }
}

static __force_inline uint32_t audio_meter_now(void) {
#if AUDIO_METER
    return m33_hw->dwt_cyccnt;
#else
    return 0;
#endif
}

static __force_inline void audio_meter_add(uint32_t start) {
#if AUDIO_METER
    uint32_t spent = m33_hw->dwt_cyccnt - start;
    audio_meter_samples++;
    audio_meter_cycles += spent;
    if (spent > audio_meter_max) {
        audio_meter_max = spent;
    }
#else
    (void)start;
#endif
}

static void audio_meter_reset(void) {
#if AUDIO_METER
    uint32_t save = save_and_disable_interrupts();
    audio_meter_samples = 0;
    audio_meter_cycles = 0;
    audio_meter_max = 0;
    restore_interrupts(save);
#endif
}

// Writes both output levels. GP4/GP5 share a PWM slice (channels A and B), so
// one store updates both; pins on different slices take a masked write each.
static __force_inline void audio_write_levels(uint16_t level_l, uint16_t level_r) {
    if (audio_out_cc_l == audio_out_cc_r) {
        *audio_out_cc_l = ((uint32_t)level_l << audio_out_shift_l) | ((uint32_t)level_r << audio_out_shift_r);
    } else {
        hw_write_masked(audio_out_cc_l, (uint32_t)level_l << audio_out_shift_l, 0xFFFFu << audio_out_shift_l);
        hw_write_masked(audio_out_cc_r, (uint32_t)level_r << audio_out_shift_r, 0xFFFFu << audio_out_shift_r);
    }
}

// Control tick: register writes, the sequencer and the envelopes, once every
// MIA_AUDIO_SAMPLES_PER_TICK samples. Nothing here reads an oscillator, and the
// oscillators read only the envelope level, so stepping every envelope before
// the mix is the same as stepping each one inside it.
static __force_inline void audio_control_tick(void) {
    audio_seq_clock++;
    audio_drain_queue(16);
    audio_replay_changed(AUDIO_REPLAY_PER_TICK);

    for (uint8_t i = 0; i < MIA_AUDIO_VOICE_COUNT; i++) {
        audio_seq_step(i);
    }
    for (uint8_t i = 0; i < MIA_AUDIO_VOICE_COUNT; i++) {
        audio_update_envelope(&audio_voices[i]);
    }
}

// Runs at MIA_AUDIO_SAMPLE_RATE on core 0. Everything it calls is inlined into
// it or placed in RAM, so no sample waits on the flash cache.
static void __isr __attribute__((optimize("O3")))
__time_critical_func(audio_irq_handler)(void) {
    uint32_t start = audio_meter_now();
    pwm_hw->intr = audio_irq_mask;

    if (audio_subsample == 0) {
        audio_control_tick();
    }
    if (++audio_subsample == MIA_AUDIO_SAMPLES_PER_TICK) {
        audio_subsample = 0;
    }

    // The oscillators step together, so SYNC and RING see their source's
    // same sample: first every phase moves on (and the noise clocks 16 times
    // a cycle), then hard sync restarts phases, then the waveforms are read.
    uint32_t msb_rising = 0;

    for (uint8_t i = 0; i < MIA_AUDIO_VOICE_COUNT; i++) {
        audio_voice_t *voice = &audio_voices[i];
        uint32_t old = voice->phase;
        uint32_t now = old + voice->phase_inc;

        voice->phase = now;
        msb_rising |= ((now & ~old) >> 31) << i;
        if ((voice->waveform & MIA_AUDIO_WAVE_NOISE) && ((now ^ old) >> 28)) {
            audio_clock_lfsr(voice);
        }
    }
    for (uint8_t i = 0; i < MIA_AUDIO_VOICE_COUNT; i++) {
        audio_voice_t *voice = &audio_voices[i];
        if ((voice->control & MIA_AUDIO_CONTROL_SYNC) && (msb_rising & (1u << voice->mod_source))) {
            voice->phase = 0;
        }
    }

    int32_t sample_l = 0;
    int32_t sample_r = 0;
    int32_t filter_l = 0;
    int32_t filter_r = 0;
    uint8_t route = audio_filter.route;

    for (uint8_t i = 0; i < MIA_AUDIO_VOICE_COUNT; i++) {
        audio_voice_t *voice = &audio_voices[i];

        int32_t sample = audio_next_sample(voice, audio_voices[voice->mod_source].phase);
        sample = (sample * (int32_t)(voice->vol >> 16)) >> 8;
        sample = (sample * (int32_t)voice->volume) >> 8;

        int32_t left = (sample * voice->pan_l) >> 7;
        int32_t right = (sample * voice->pan_r) >> 7;
        if (route & (1u << i)) {
            filter_l += left;
            filter_r += right;
        } else {
            sample_l += left;
            sample_r += right;
        }
    }

    if (route) {
        sample_l += audio_filter_run(&audio_filter.s1_l, &audio_filter.s2_l, filter_l);
        sample_r += audio_filter_run(&audio_filter.s1_r, &audio_filter.s2_r, filter_r);
    } else {
        audio_filter.s1_l = audio_filter.s2_l = audio_filter.s1_r = audio_filter.s2_r = 0;
    }

    int32_t master_gain = audio_master_gain();
    sample_l = (sample_l * master_gain) >> 8;
    sample_r = (sample_r * master_gain) >> 8;

    int32_t max_val = (1 << (AUDIO_PWM_BITS - 1)) - 1;
    int32_t min_val = -(1 << (AUDIO_PWM_BITS - 1));

    if (sample_l < min_val) sample_l = min_val;
    if (sample_l > max_val) sample_l = max_val;
    if (sample_r < min_val) sample_r = min_val;
    if (sample_r > max_val) sample_r = max_val;

    audio_write_levels((uint16_t)(sample_l + AUDIO_PWM_CENTER), (uint16_t)(sample_r + AUDIO_PWM_CENTER));
    audio_meter_add(start);
}

static void audio_set_irq_rate(void) {
    uint32_t wrap = clock_get_hz(clk_sys) / MIA_AUDIO_SAMPLE_RATE;
    if (wrap == 0) {
        wrap = 1;
    }
    if (wrap > 65536u) {
        wrap = 65536u;
    }
    pwm_set_wrap(AUDIO_IRQ_SLICE, wrap - 1u);
}

static void audio_set_pwm_center(void) {
    uint16_t center = audio_parked ? (uint16_t)((AUDIO_PARK_WRAP + 1u) / 2u) : (uint16_t)AUDIO_PWM_CENTER;
    pwm_set_chan_level(AUDIO_L_SLICE, AUDIO_L_CHAN, center);
    pwm_set_chan_level(AUDIO_R_SLICE, AUDIO_R_CHAN, center);
}

// Follows clk_sys: the sample timer's period, and whether the engine can run
// at all (AUDIO_MIN_CYCLES_PER_SAMPLE). Call with the audio IRQ disabled.
static void audio_apply_clock(void) {
    audio_parked = clock_get_hz(clk_sys) / MIA_AUDIO_SAMPLE_RATE < AUDIO_MIN_CYCLES_PER_SAMPLE;

    uint32_t wrap = audio_parked ? AUDIO_PARK_WRAP : (1u << AUDIO_PWM_BITS) - 1u;
    pwm_set_wrap(AUDIO_L_SLICE, wrap);
    if (AUDIO_R_SLICE != AUDIO_L_SLICE) {
        pwm_set_wrap(AUDIO_R_SLICE, wrap);
    }
    audio_set_pwm_center();
    audio_set_irq_rate();
    audio_meter_reset();
}

void mia_audio_init(void) {
    audio_out_cc_l = &pwm_hw->slice[AUDIO_L_SLICE].cc;
    audio_out_cc_r = &pwm_hw->slice[AUDIO_R_SLICE].cc;
    audio_out_shift_l = AUDIO_L_CHAN ? 16u : 0u;
    audio_out_shift_r = AUDIO_R_CHAN ? 16u : 0u;
    audio_irq_mask = 1u << AUDIO_IRQ_SLICE;

#if AUDIO_METER
    m33_hw->demcr |= M33_DEMCR_TRCENA_BITS;
    m33_hw->dwt_ctrl |= M33_DWT_CTRL_CYCCNTENA_BITS;
#endif

    pwm_config config = pwm_get_default_config();
    pwm_config_set_wrap(&config, ((1u << AUDIO_PWM_BITS) - 1u));

    pwm_init(AUDIO_L_SLICE, &config, true);
    if (AUDIO_R_SLICE != AUDIO_L_SLICE) {
        pwm_init(AUDIO_R_SLICE, &config, true);
    }

    pwm_config irq_config = pwm_get_default_config();
    pwm_init(AUDIO_IRQ_SLICE, &irq_config, true);

    audio_set_pwm_center();

    gpio_set_drive_strength(MIA_AUDIO_L_PIN, GPIO_DRIVE_STRENGTH_2MA);
    gpio_set_drive_strength(MIA_AUDIO_R_PIN, GPIO_DRIVE_STRENGTH_2MA);
    gpio_set_slew_rate(MIA_AUDIO_L_PIN, GPIO_SLEW_RATE_SLOW);
    gpio_set_slew_rate(MIA_AUDIO_R_PIN, GPIO_SLEW_RATE_SLOW);
    gpio_disable_pulls(MIA_AUDIO_L_PIN);
    gpio_disable_pulls(MIA_AUDIO_R_PIN);
    gpio_set_function(MIA_AUDIO_L_PIN, GPIO_FUNC_PWM);
    gpio_set_function(MIA_AUDIO_R_PIN, GPIO_FUNC_PWM);

    for (uint32_t i = 0; i < 256u; i++) {
        audio_sine_table[i] = (uint8_t)lround(127.5 + sin((M_PI * 2.0 / 256.0) * (double)i) * 127.5);
    }

    irq_set_priority(PWM_IRQ_WRAP_0, PICO_DEFAULT_IRQ_PRIORITY + 0x10);
    audio_apply_clock();
    mia_audio_reset_runtime_state();
}

// Runs after every PHI2 speed change, whether or not audio is on, so a clock
// too slow for the engine also parks an idle output (see AUDIO_PARK_WRAP).
void mia_audio_reclock(void) {
    irq_set_enabled(PWM_IRQ_WRAP_0, false);
    audio_apply_clock();
    pwm_clear_irq(AUDIO_IRQ_SLICE);
    if (audio_active && !audio_parked) {
        irq_set_enabled(PWM_IRQ_WRAP_0, true);
    }
}

void mia_audio_enable(void) {
    irq_set_enabled(PWM_IRQ_WRAP_0, false);
    pwm_set_irq_enabled(AUDIO_IRQ_SLICE, false);

    audio_queue_head = 0;
    audio_queue_tail = 0;
    audio_queue_overflow = false;
    audio_changed = false;
    audio_replaying = false;
    audio_subsample = 0;
    audio_sync_from_memory();

    audio_apply_clock();
    pwm_clear_irq(AUDIO_IRQ_SLICE);
    irq_set_exclusive_handler(PWM_IRQ_WRAP_0, audio_irq_handler);
    pwm_set_irq_enabled(AUDIO_IRQ_SLICE, true);
    audio_active = true;
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_STATUS] =
        (mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_STATUS] & (uint8_t)~MIA_AUDIO_STATUS_QUEUE_OVERFLOW) |
        MIA_AUDIO_STATUS_ACTIVE;
    mia_status_set_flag(MIA_STAT_AUDIO_ACTIVE);
    if (!audio_parked) {
        irq_set_enabled(PWM_IRQ_WRAP_0, true);
    }
}

void mia_audio_stop(void) {
    irq_set_enabled(PWM_IRQ_WRAP_0, false);
    pwm_set_irq_enabled(AUDIO_IRQ_SLICE, false);
    pwm_clear_irq(AUDIO_IRQ_SLICE);

    audio_active = false;
    audio_set_pwm_center();
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_STATUS] &= (uint8_t)~MIA_AUDIO_STATUS_ACTIVE;
    mia_status_clear_flag(MIA_STAT_AUDIO_ACTIVE);
}

void mia_audio_reset(void) {
    mia_audio_stop();
    mia_audio_reset_runtime_state();
}

void mia_audio_reset_runtime_state(void) {
    mia_audio_stop();

    memset(&mem[MIA_AUDIO_STATE_OFFSET], 0, MIA_AUDIO_STATE_SIZE);
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_VERSION] = MIA_AUDIO_VERSION;
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_VOLUME] = MIA_AUDIO_MASTER_VOLUME_DEFAULT;
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_CHANNELS] = MIA_AUDIO_VOICE_COUNT;
    // RATE is the tick rate: the unit of NOTE/TIE/REST durations.
    audio_write_u16(MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_RATE_L, MIA_AUDIO_TICK_RATE);
    mem[MIA_AUDIO_HEADER_OFFSET + MIA_AUDIO_HEADER_FLAGS] = MIA_AUDIO_FLAG_STEREO;
    audio_master_volume = MIA_AUDIO_MASTER_VOLUME_DEFAULT;

    for (uint8_t voice = 0; voice < MIA_AUDIO_VOICE_COUNT; voice++) {
        uint32_t base = audio_voice_base(voice);
        mem[base + MIA_AUDIO_VOICE_PULSE_WIDTH] = 128;
        mem[base + MIA_AUDIO_VOICE_SUSTAIN_RELEASE] = 0xF5;
        mem[base + MIA_AUDIO_VOICE_WAVEFORM] = MIA_AUDIO_WAVE_PULSE;
        mem[base + MIA_AUDIO_VOICE_PAN] = 0;
        mem[base + MIA_AUDIO_VOICE_VOLUME] = MIA_AUDIO_VOICE_VOLUME_DEFAULT;
        audio_reset_voice_state(voice);
        mem[base + MIA_AUDIO_VOICE_MOD_SOURCE] = audio_voices[voice].mod_source;
    }
    audio_filter_reset_state();

    audio_queue_head = 0;
    audio_queue_tail = 0;
    audio_queue_overflow = false;
    audio_changed = false;
    audio_replaying = false;

    // Background sequencer: forget every voice's track. The track bytes stay
    // wherever the program put them - nothing in MIA RAM belongs to the
    // sequencer (see docs/audio-sequencer.md).
    for (uint8_t voice = 0; voice < MIA_AUDIO_VOICE_COUNT; voice++) {
        audio_seq_reset_voice(voice);
    }

    audio_configure_indexes();
}

void __not_in_flash_func(mia_audio_core1_on_write)(uint32_t offset, uint8_t value) {
    if (!audio_active ||
        offset < MIA_AUDIO_STATE_OFFSET ||
        offset >= MIA_AUDIO_STATE_OFFSET + MIA_AUDIO_STATE_SIZE) {
        return;
    }

    uint8_t next = (audio_queue_head + 1u) & (AUDIO_QUEUE_SIZE - 1u);
    if (next == audio_queue_tail) {
        audio_queue_overflow = true;
        error_defer(ERROR_DEFER_AUDIO_QUEUE_OVERFLOW);
        return;
    }

    uint8_t head = audio_queue_head;
    audio_queue[head].loc = (uint8_t)(offset - MIA_AUDIO_STATE_OFFSET);
    audio_queue[head].value = value;
    __dmb();
    audio_queue_head = next;
}

// Core 0, for MIA RAM that changed without the bus write hook: a block copy or
// a file load. The part of offset..offset+len-1 inside the audio block is
// replayed into the running sound by the next control ticks.
void __not_in_flash_func(mia_audio_ram_changed)(uint32_t offset, uint32_t len) {
    const uint32_t start = MIA_AUDIO_STATE_OFFSET;
    const uint32_t end = MIA_AUDIO_STATE_OFFSET + MIA_AUDIO_STATE_SIZE;
    if (!audio_active || len == 0u || offset >= end || (offset < start && len <= start - offset)) {
        return;
    }
    uint8_t lo = (uint8_t)(offset > start ? offset - start : 0u);
    uint8_t hi = (uint8_t)((offset + len < end ? offset + len : end) - start - 1u);

    uint32_t save = save_and_disable_interrupts();
    if (!audio_changed) {
        audio_changed_lo = lo;
        audio_changed_hi = hi;
        audio_changed = true;
    } else {
        if (lo < audio_changed_lo) {
            audio_changed_lo = lo;
        }
        if (hi > audio_changed_hi) {
            audio_changed_hi = hi;
        }
    }
    restore_interrupts(save);
}

bool mia_audio_is_active(void) {
    return audio_active;
}

void mia_audio_print_summary(void) {
    printf("  Audio:  %s  %u Hz  %u voices  stereo GPIO %u/%u\n",
           audio_active ? "active" : "stopped",
           MIA_AUDIO_SAMPLE_RATE,
           MIA_AUDIO_VOICE_COUNT,
           MIA_AUDIO_L_PIN,
           MIA_AUDIO_R_PIN);
}

void mia_audio_print_meter(bool reset) {
#if AUDIO_METER
    uint32_t save = save_and_disable_interrupts();
    uint32_t samples = audio_meter_samples;
    uint64_t cycles = audio_meter_cycles;
    uint32_t max = audio_meter_max;
    restore_interrupts(save);

    if (samples == 0) {
        printf("  isr:       no samples measured yet\n");
    } else {
        uint32_t avg = (uint32_t)(cycles / samples);
        uint32_t per_sample = clock_get_hz(clk_sys) / MIA_AUDIO_SAMPLE_RATE;
        // Share of core 0 from the average, in tenths of a percent.
        uint32_t load = (uint32_t)((uint64_t)avg * 1000u / per_sample);
        printf("  isr:       avg %lu cycles, max %lu, of %lu per sample (%lu.%lu%% of core 0) over %lu samples\n",
               (unsigned long)avg, (unsigned long)max, (unsigned long)per_sample,
               (unsigned long)(load / 10u), (unsigned long)(load % 10u), (unsigned long)samples);
    }
    if (reset) {
        audio_meter_reset();
    }
#else
    (void)reset;
    printf("  isr:       no cycle counter on this build\n");
#endif
}

void mia_audio_print_status(void) {
    printf("Audio:\n");
    printf("  state:     %s%s\n", audio_active ? "active" : "stopped",
           audio_parked ? " (paused: clk_sys too slow for the engine)" : "");
    printf("  rate:      %u Hz output, %u Hz sequencer/envelope tick\n", MIA_AUDIO_SAMPLE_RATE, MIA_AUDIO_TICK_RATE);
    mia_audio_print_meter(false);
    printf("  voices:    %u\n", MIA_AUDIO_VOICE_COUNT);
    printf("  volume:    %u/15 (master)\n", audio_master_volume & MIA_AUDIO_MASTER_VOLUME_MAX);
    printf("  pins:      L GPIO%u  R GPIO%u  IRQ-slice GPIO%u\n",
           MIA_AUDIO_L_PIN, MIA_AUDIO_R_PIN, MIA_AUDIO_IRQ_PIN);
    printf("  block:     $%05X-$%05X\n",
           MIA_AUDIO_STATE_OFFSET,
           MIA_AUDIO_STATE_OFFSET + MIA_AUDIO_STATE_SIZE - 1u);
    printf("  indexes:   all:$%02X  ch0:$%02X ch1:$%02X ch2:$%02X ch3:$%02X  header:$%02X  filter:$%02X\n",
           MIA_AUDIO_INDEX_ALL,
           MIA_AUDIO_INDEX_VOICE0,
           MIA_AUDIO_INDEX_VOICE1,
           MIA_AUDIO_INDEX_VOICE2,
           MIA_AUDIO_INDEX_VOICE3,
           MIA_AUDIO_INDEX_HEADER,
           MIA_AUDIO_INDEX_FILTER);
    printf("  filter:    cutoff:%u Hz  resonance:%u  mode:%s%s%s  route:$%X\n",
           (unsigned)audio_read_u16(MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_CUTOFF_L),
           (unsigned)mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_RESONANCE],
           (mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_MODE] & MIA_AUDIO_FILTER_MODE_LOW_PASS) ? "LP " : "",
           (mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_MODE] & MIA_AUDIO_FILTER_MODE_BAND_PASS) ? "BP " : "",
           (mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_MODE] & MIA_AUDIO_FILTER_MODE_HIGH_PASS) ? "HP" : "",
           (unsigned)mem[MIA_AUDIO_FILTER_OFFSET + MIA_AUDIO_FILTER_ROUTE]);
    printf("  queue:     head:%u tail:%u overflow:%s\n",
           (unsigned)audio_queue_head,
           (unsigned)audio_queue_tail,
           audio_queue_overflow ? "yes" : "no");

    for (uint8_t voice = 0; voice < MIA_AUDIO_VOICE_COUNT; voice++) {
        uint32_t base = audio_voice_base(voice);
        uint16_t freq_q4 = audio_read_u16(base + MIA_AUDIO_VOICE_FREQ_L);
        uint8_t attack_decay = mem[base + MIA_AUDIO_VOICE_ATTACK_DECAY];
        uint8_t sustain_release = mem[base + MIA_AUDIO_VOICE_SUSTAIN_RELEASE];
        uint8_t control = mem[base + MIA_AUDIO_VOICE_CONTROL];

        printf("  ch%u:      freq:%u.%u Hz  wave:$%02X  pulse:%u  vol:%u  pan:%d  AD:%X/%X  SR:%X/%X  gate:%s%s%s  mod:%u\n",
               voice,
               freq_q4 >> 4,
               (unsigned)((freq_q4 & 0x0Fu) * 10u / 16u),
               (unsigned)mem[base + MIA_AUDIO_VOICE_WAVEFORM],
               (unsigned)mem[base + MIA_AUDIO_VOICE_PULSE_WIDTH],
               (unsigned)mem[base + MIA_AUDIO_VOICE_VOLUME],
               (int8_t)mem[base + MIA_AUDIO_VOICE_PAN],
               attack_decay >> 4,
               attack_decay & 0x0Fu,
               sustain_release >> 4,
               sustain_release & 0x0Fu,
               (control & MIA_AUDIO_CONTROL_GATE) ? "on" : "off",
               (control & MIA_AUDIO_CONTROL_SYNC) ? " sync" : "",
               (control & MIA_AUDIO_CONTROL_RING) ? " ring" : "",
               (unsigned)(mem[base + MIA_AUDIO_VOICE_MOD_SOURCE] & (MIA_AUDIO_VOICE_COUNT - 1u)));
    }
}

static void audio_configure_indexes(void) {
    audio_configure_index(MIA_AUDIO_INDEX_ALL, MIA_AUDIO_STATE_OFFSET, MIA_AUDIO_STATE_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_VOICE0, MIA_AUDIO_VOICE_OFFSET(0), MIA_AUDIO_VOICE_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_VOICE1, MIA_AUDIO_VOICE_OFFSET(1), MIA_AUDIO_VOICE_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_VOICE2, MIA_AUDIO_VOICE_OFFSET(2), MIA_AUDIO_VOICE_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_VOICE3, MIA_AUDIO_VOICE_OFFSET(3), MIA_AUDIO_VOICE_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_HEADER, MIA_AUDIO_HEADER_OFFSET, MIA_AUDIO_HEADER_SIZE);
    audio_configure_index(MIA_AUDIO_INDEX_FILTER, MIA_AUDIO_FILTER_OFFSET, MIA_AUDIO_FILTER_SIZE);

    // Sequencer status: parked at voice offset $09 so PLAYING(v)/CUE(v) can
    // poll SEQ_NOTE_INDEX_L/H and SEQ_STATUS without stepping through the
    // rest of the record first. 3 bytes, wraps back to $09 after $0B.
    audio_configure_index(MIA_AUDIO_INDEX_SEQ_VOICE0,
                           audio_voice_base(0) + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_L, 3u);
    audio_configure_index(MIA_AUDIO_INDEX_SEQ_VOICE1,
                           audio_voice_base(1) + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_L, 3u);
    audio_configure_index(MIA_AUDIO_INDEX_SEQ_VOICE2,
                           audio_voice_base(2) + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_L, 3u);
    audio_configure_index(MIA_AUDIO_INDEX_SEQ_VOICE3,
                           audio_voice_base(3) + MIA_AUDIO_VOICE_SEQ_NOTE_INDEX_L, 3u);
}

static void audio_configure_index(uint8_t index_id, uint32_t start, uint32_t length) {
    idx[index_id].current_addr = start;
    idx[index_id].default_addr = start;
    idx[index_id].limit_addr = start + length;
    idx[index_id].step = 1u;
    idx[index_id].flags = (1u << IDX_FLAG_R_STP_ENA) |
                          (1u << IDX_FLAG_W_STP_ENA) |
                          (1u << IDX_FLAG_WRAP_ENA);
    idx[index_id].reserved = 0;
}
