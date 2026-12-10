# MIA (Multifunction Interface Adapter)

MIA is the Raspberry Pi Pico 2 W based interface adapter for the Clementina 6502 computer. It appears to the 6502 as a 32-byte register block at `$FFE0-$FFFF`, generates the 6502 `PHI2` clock, handles the data bus with PIO/DMA, provides 256 KiB of internal RAM behind indexed windows, and boots Clementina by exposing a small loader through the reset vector.

The firmware executes most code from flash/XIP while keeping the time-critical PIO/DMA register path in RAM.

## Hardware role

- Emulates the top 32 bytes of the 6502 address space as MIA registers.
- Drives `PHI2` from PIO. The MIA default rate is `1.2 MHz` and can be changed through configuration registers.
- Drives active-low `IRQB` when enabled interrupt flags are pending.
- Drives active-low `RESB` during startup and while the external MIA reset request line is asserted.
- Uses PIO state machines and DMA to read and write register bytes fast enough for bus cycles.
- Provides two CPU-facing indexed memory windows, `IDX A` and `IDX B`, backed by MIA RAM.

## Boot and runtime modes

MIA starts in loader mode. During initialization it writes a tiny 6502 program into the register block and points the reset vector at `$FFE0`. The loader streams `kernel.bin`, embedded at build time as `kernel_data`, into Clementina RAM starting at `$0400` (right after working RAM; the kernel+WozMon+BASIC image grows upward from there). Once the embedded kernel bytes are consumed, MIA switches to normal mode and sets `MIA_STAT_MASTER_MODE`.

The loader program uses `$FFEA-$FFEC` as well, the bytes that hold `MIA_STATUS` and `MIA_ERROR` in normal mode. In loader mode MIA keeps the status word and the error queue in its own RAM and leaves those bytes to the loader; the console `status` and `errors` commands show the real values in both modes. When MIA enters normal mode it copies the status word in and loads the head of the error queue into `$FFEC`, so errors queued during boot reach the 6502 (with `IRQ_ERROR` raised again).

In normal mode, register reads and writes operate as the interface described below. The main loop also services requested `PHI2` speed changes and reset requests.

## Wi-Fi video output

The video design is documented under `docs/`. MIA uses a client-paced remote
video model: the 6502 writes video state into MIA RAM, and a host client mirrors
the syncable render state and renders the pixels. Page 0 of the video region is
local MIA/6502 control state and is not sent to the client. That local page
includes `LAST_RESPONSE_DIRTY_PAGES`, which lets 6502 programs detect when the
latest stable video update result was large, such as after a full refresh or a
slow Wi-Fi period.

The firmware includes the real UDP video service. It listens on UDP port `6502`
by default; override it with `MIA_VIDEO_UDP_PORT` at build time if needed. Until
MIA is on a network (see [Wi-Fi setup](#wi-fi-setup)), UDP video waits.

## Wi-Fi setup

MIA joins a Wi-Fi network, or starts its own access point, once when the Pico
boots, before the 6502 starts. It reads its settings from a `WIFI.CFG` file in
the root folder of the SD card:

```ini
# Clementina Wi-Fi settings
ssid = your-network
password = your-password
```

- Each line is `key = value`. The keys are `ssid`, `password`, and `mode`, in
  any letter case. Blank lines and lines starting with `#` are ignored.
- Spaces around keys and values are trimmed, so an SSID or password cannot
  start or end with a space. Windows line endings are fine.
- `mode` is `sta` (join the network named by `ssid`, the default), `ap` (start
  an access point named `ssid` at `192.168.4.1`; clients need a static address
  in `192.168.4.x`), or `off` (no Wi-Fi at boot; no `ssid` needed, but one given here is the network a bare `wifi connect` joins).
- `ssid` is 1 to 32 characters. Leave `password` empty or out for an open
  network; otherwise it is 8 to 63 characters.
- The file is at most 512 bytes. An unknown key or a line without `=` makes MIA
  ignore the whole file.

When there is no SD card, no `WIFI.CFG`, or the file breaks a rule, MIA prints
the reason on the USB console (never the password) and uses the settings built
into the firmware instead:

```sh
MIA_WIFI_SSID="your-ssid" MIA_WIFI_PASSWORD="your-password" make build
```

`MIA_WIFI_MODE` (`sta`, `ap`, or `off`) picks the build-time mode. It defaults
to `sta` when `MIA_WIFI_SSID` is set and to `off` otherwise. With neither a
usable file nor build settings, MIA boots with Wi-Fi off.

A join tries up to three times, 30 seconds each with a 2-second pause between
attempts, because the first join after power-up often fails with a link (`-8`)
or timeout (`-2`) error while the radio and the access point settle. A wrong
password (`-7`) stops at once. With no network in reach the boot join takes
about 95 seconds before the 6502 starts.

MIA reads `WIFI.CFG` only at boot, so restart the Pico after editing it. It
keeps the settings it read (or the build settings) in memory, and `wifi connect`
or `wifi ap` with no SSID uses them again without touching the card: `wifi
connect` when the settings are for `sta`, or for `off` with an `ssid`, and `wifi
ap` when they are for `ap`. The USB console commands `wifi connect <ssid>
[password]`, `wifi ap <ssid> [password]`, and `wifi off` change the connection
until the next boot without touching the file. `status wifi` shows where the
boot settings came from (`config: WIFI.CFG` or `config: build`).

## Input subsystem

The input design is documented under `docs/`. MIA exposes a text FIFO, fixed
Keyboard/Keypad and Consumer HID bitmaps, mouse state, and four gamepad slots to
the 6502.
See [docs/input.md](docs/input.md),
[docs/input-programmer-guide.md](docs/input-programmer-guide.md), and
[docs/input-protocol.md](docs/input-protocol.md).

The console command `input console` feeds terminal key presses into the input
FIFO until `Ctrl+Q`, turning the terminal's cursor, Home, Insert and Delete
sequences into Clementina key codes ([docs/input.md](docs/input.md#key-codes)). The
console command `input wifi` enables the Wi-Fi input listener on UDP port
`6503` and accepts one client at a time. The build-time
default input mode is selected with `MIA_INPUT_DEFAULT_MODE` and defaults to
`wifi`. The 6502 can change input modes at any point with the
`CMD_INPUT_SET_MODE` command. Input mode `2` is reserved for a USB keyboard on
a later board: rev 1 is powered through the Pico's USB port, so MIA reports
that mode as unavailable.
Console input is text-only.

## PWM audio subsystem

The audio design is documented under `docs/`. MIA exposes a 4-voice stereo PWM
PSG intended for SID-era music and sound effects rather than sample playback or
FM synthesis. The 6502 writes compact voice registers in MIA RAM; the audio IRQ
handles oscillator stepping, ADSR envelopes, panning, mixing, and PWM output.
See [docs/audio.md](docs/audio.md) and
[docs/audio-programmer-guide.md](docs/audio-programmer-guide.md).

The default outputs are GPIO 4 for left and GPIO 5 for right, at 48 kHz. GPIO 28
is used as an internal PWM slice timer for the 48 kHz sample interrupt and is not
driven as an audio output. These can be overridden at build time with
`MIA_AUDIO_L_PIN`, `MIA_AUDIO_R_PIN`, and `MIA_AUDIO_IRQ_PIN`.

## SD and FAT filesystem subsystem

The SD design is documented under `docs/`. MIA exposes SPI SD raw-sector access
and a small read/write FAT file interface to the 6502. The 6502 writes paths and
request fields into MIA RAM, triggers asynchronous SD/FS commands, and streams
sector or file data through indexed windows.
See [docs/sd.md](docs/sd.md) and
[docs/sd-programmer-guide.md](docs/sd-programmer-guide.md).

The default SD pins use `SPI0`: MISO GPIO 0, CS GPIO 1, SCK GPIO 2, and MOSI
GPIO 3. These can be overridden at build time with `MIA_SD_SPI_INSTANCE`,
`MIA_SD_MISO_PIN`, `MIA_SD_CS_PIN`, `MIA_SD_SCK_PIN`, `MIA_SD_MOSI_PIN`, and
`MIA_SD_SPI_FAST_BAUD`. The chunked SD job service budget can be tuned with
`MIA_SD_SERVICE_BUDGET_US`.

## Register Map

MIA exposes 32 internal registers. The 6502 uses them at `$FFE0-$FFFF`.

The board selects MIA for the whole `$E000-$FFFF` block, but MIA is wired to
A0-A4 only, so the 32 registers repeat every 32 bytes across `$E000-$FFDF`.
Those mirrors are the same registers, side effects included: a read at
`$E010` clears pending IRQs just like `$FFF0`. Programs use only
`$FFE0-$FFFF` and leave `$E000-$FFDF` alone.

| Register | Clementina | Name | Description |
| -------- | ---------- | ---- | ----------- |
| `00` | `$FFE0` | `IDXA_PORT` | Data port for the index selected by `IDXA_SELECT`. Reads return the current RAM byte, then optionally step index A and preload the next byte. Writes store the byte to RAM, then optionally step index A and refresh the port. |
| `01` | `$FFE1` | `IDXA_SELECT` | Selects which of the 256 index descriptors is attached to index window A. Writing a selector also preloads `IDXA_PORT` from that index's current address. |
| `02` | `$FFE2` | `CFG_SELECT` | Selects a configuration register. Writing this register loads the selected config value into `CFG_PORT`. |
| `03` | `$FFE3` | `CFG_PORT` | Configuration data port. After selecting a config id, this register contains the current config value. Writes to this register update the selected config entry. |
| `04` | `$FFE4` | `IDXB_PORT` | Data port for the index selected by `IDXB_SELECT`. Behaves like `IDXA_PORT`, but uses index window B and B-specific wrap IRQs. |
| `05` | `$FFE5` | `IDXB_SELECT` | Selects which index descriptor is attached to index window B. Writing a selector also preloads `IDXB_PORT` from that index's current address. |
| `06` | `$FFE6` | `CMD_PARAM1` | First command parameter. Latched into the command FIFO message when `CMD_TRIGGER` is written. |
| `07` | `$FFE7` | `CMD_PARAM2` | Second command parameter. Latched into the command FIFO message when `CMD_TRIGGER` is written. |
| `08` | `$FFE8` | `CMD_PARAM3` | Third command parameter. Latched into the command FIFO message when `CMD_TRIGGER` is written. |
| `09` | `$FFE9` | `CMD_TRIGGER` | Command id. Writing queues `[command id, param1, param2, param3]` to core 0's command handler if the multicore FIFO is ready. |
| `0A` | `$FFEA` | `STATUS_L` | Low byte of the 16-bit status register. |
| `0B` | `$FFEB` | `STATUS_H` | High byte of the 16-bit status register. |
| `0C` | `$FFEC` | `ERROR_L` | Error queue read port. Reading this address pulls the next queued error into `ERROR_L`; zero means no error. |
| `0D` | `$FFED` | `ERROR_H` | High byte of the error register. Currently unused by the error queue. |
| `0E` | `$FFEE` | `IRQ_MASK_L` | Low byte of the IRQ mask. After writes, MIA re-evaluates the IRQ output. |
| `0F` | `$FFEF` | `IRQ_MASK_H` | High byte of the IRQ mask. After writes, MIA re-evaluates the IRQ output. |
| `10` | `$FFF0` | `IRQ_STATUS_L` | Low byte of pending IRQ flags. Read-to-clear: reading this address clears all `IRQ_STATUS` bits and deasserts the IRQ line. Read `$FFF1` first if high-byte flags are needed. |
| `11` | `$FFF1` | `IRQ_STATUS_H` | High byte of pending IRQ flags. Bit 15 (`IRQ_TRIGGERED`) is the aggregate summary. Passive read — no side effect; read before `$FFF0` to sample high-byte flags. |
| `12` | `$FFF2` | `INPUT_STATUS` | Text availability, held digital input, and active-source flags. |
| `13` | `$FFF3` | `INPUT_CHAR` | Text FIFO read port. Reading pops one byte, or returns `$00` when empty. |
| `14` | `$FFF4` | `INPUT_CHAR_COUNT` | Number of bytes currently queued in the text FIFO. |
| `15` | `$FFF5` | `MIA_CTX` | Context stack for interrupt handlers. Writing `$01` saves the state below, writing `$02` restores it; other values do nothing. Reads return the last value written. See [Context stack](#context-stack). |
| `16-19` | `$FFF6-$FFF9` | `RESERVED` | Reserved register bytes. |
| `1A` | `$FFFA` | `NMI_VECTOR_L` | Low byte of the 6502 NMI vector exposed by MIA. |
| `1B` | `$FFFB` | `NMI_VECTOR_H` | High byte of the 6502 NMI vector exposed by MIA. |
| `1C` | `$FFFC` | `RESET_VECTOR_L` | Low byte of the 6502 reset vector. Loader mode initializes this to `$FFE0`. |
| `1D` | `$FFFD` | `RESET_VECTOR_H` | High byte of the 6502 reset vector. Loader mode initializes this to `$FFE0`. |
| `1E` | `$FFFE` | `IRQ_BRK_VECTOR_L` | Low byte of the 6502 IRQ/BRK vector exposed by MIA. |
| `1F` | `$FFFF` | `IRQ_BRK_VECTOR_H` | High byte of the 6502 IRQ/BRK vector exposed by MIA. |

## Context stack

An interrupt handler that uses MIA's index windows, configuration registers or
command parameters changes state the interrupted code may be in the middle of
using: which descriptor each window points at, which configuration field is
selected, parameters staged before `CMD_TRIGGER`, and the position of the
descriptors it streams through. `MIA_CTX` saves and restores all of that:

```asm
irq:    pha
        lda #$01        ; MIA_CTX_PUSH
        sta $FFF5
        ; ... use the windows, CFG and commands freely ...
        lda #$02        ; MIA_CTX_POP
        sta $FFF5
        pla
        rti
```

A push saves `IDXA_SELECT`, `IDXB_SELECT`, `CFG_SELECT`, `CMD_PARAM1-3` and the
full records of the two descriptors bound to the windows. A pop restores them
and reloads `IDXA_PORT`, `IDXB_PORT` and `CFG_PORT`, as select writes do. The
stack is four deep, enough for an IRQ interrupted by an NMI.

- A push past four reports `ERROR_CTX_OVERFLOW`, and a pop with nothing saved
  reports `ERROR_CTX_UNDERFLOW`.
- Descriptors other than the two bound at the push are not saved.
- A command the handler triggers still runs. It reads its descriptors when
  core 0 runs it, not when it is triggered. So if the command uses a descriptor
  the pop restores, wait for `MIA_STAT_CMD_RUNNING` to clear before popping.
- Core 1 handles the write like a select write, so the ports are ready for the
  next access.
- Reset empties the stack.

## Indexed RAM

MIA reserves 256 KiB of RAM. It is accessed through 256 index descriptors, each 16 bytes wide:

| Field | Size | Description |
| ----- | ---- | ----------- |
| `current_addr` | 24 bits used | Current MIA RAM address for the index. Actual RAM access is masked to 256 KiB. |
| `default_addr` | 24 bits used | Address restored by reset-index commands and used as the forward wrap target. |
| `limit_addr` | 24 bits used | Exclusive upper limit for forward wrapping; backward wrapping jumps to `limit_addr - 1`. |
| `step` | 16 bits | Unsigned step magnitude. Direction comes from the index flags. |
| `flags` | 8 bits | Controls read/write stepping, direction, wrapping, and wrap IRQs. |
| `reserved` | 8 bits | Padding/reserved. |

Only two index descriptors are active on the CPU bus at a time: window A selected by `IDXA_SELECT`, and window B selected by `IDXB_SELECT`.

### MIA RAM map

MIA RAM is split at `$14000`. The firmware owns everything below it and
programs own everything above it.

| Range | Size | Owner | Use |
| ----- | ---- | ----- | --- |
| `$00000-$10D4F` | 68,944 B | Video | Local header and render control, palettes (`$00100`), CHR banks (`$00200`), background nametables and attributes (`$0C200`), overlay (`$10080`), OAM (`$10850`). See [video-programmer-guide.md](docs/video-programmer-guide.md). |
| `$11000-$1107F` | 128 B | Input | Input state; clock snapshot at `$11078-$1107F`. See [input.md](docs/input.md). |
| `$12000-$1205F` | 96 B | Audio | Audio registers: header, voices, filter. See [audio.md](docs/audio.md). |
| `$13000-$13BFF` | 3 KiB | SD/FS | Control block and buffers. See [sd.md](docs/sd.md). |
| `$14000-$3FFFF` | 176 KiB | Programs | Free. |

- The gaps below `$14000` (`$10D50-$10FFF`, `$11080-$11FFF`,
  `$12060-$12FFF`, `$13C00-$13FFF`) belong to the firmware too, so new
  firmware state can go there without moving anything programs use.
- The firmware touches `$14000-$3FFFF` only where a program points it (an
  index, a DMA copy, an SD transfer or a sequencer track), and no reset clears
  it. Programs choose its layout; BASIC's `TRACK` places voice `v` at
  `$14000 + v * $1000` when no address is given.
- The one exception is the serial console's `audio seq test` debug command,
  which writes its test arpeggio to the top 1 KiB (`$3FC00-$3FFFF`, 256 bytes
  per voice).

## Configuration Registers

The config interface uses `CFG_SELECT` and `CFG_PORT`. Write a config id to `$FFE2` (`CFG_SELECT`) to load its current value into `$FFE3` (`CFG_PORT`); read or write `$FFE3` to access the selected config id.

Config ids `$00-$1F` configure the index descriptor currently selected in a
window: ids `$00-$0F` act on the index selected in window A (`IDXA_SELECT`), and
ids `$10-$1F` act on the index selected in window B (`IDXB_SELECT`). The low
nibble selects the field. This lets any of the 256 index descriptors be
configured: bind it to a window with `IDXA_SELECT`/`IDXB_SELECT`, then write its
fields through `CFG_SELECT`/`CFG_PORT`. Writing a current-address byte refreshes
that window's data port from the new address, so a read right after
repositioning the index returns the new location's byte without re-selecting.

| # | CFG Index | Description |
| - | --------- | ----------- |
| `00` | `IDXA_ADDR_L` | Low byte of window A index current address. |
| `01` | `IDXA_ADDR_M` | Middle byte of window A index current address. |
| `02` | `IDXA_ADDR_H` | High byte of window A index current address. |
| `03` | `IDXA_DEF_L` | Low byte of window A index default address. |
| `04` | `IDXA_DEF_M` | Middle byte of window A index default address. |
| `05` | `IDXA_DEF_H` | High byte of window A index default address. |
| `06` | `IDXA_LIM_L` | Low byte of window A index limit address. |
| `07` | `IDXA_LIM_M` | Middle byte of window A index limit address. |
| `08` | `IDXA_LIM_H` | High byte of window A index limit address. |
| `09` | `IDXA_STP_L` | Low byte of window A index step magnitude. |
| `0A` | `IDXA_STP_H` | High byte of window A index step magnitude. |
| `0B` | `IDXA_FLAGS` | Window A index flags. |
| `0C-0F` | Reserved | Reads as zero; writes are ignored. |
| `10` | `IDXB_ADDR_L` | Low byte of window B index current address. |
| `11` | `IDXB_ADDR_M` | Middle byte of window B index current address. |
| `12` | `IDXB_ADDR_H` | High byte of window B index current address. |
| `13` | `IDXB_DEF_L` | Low byte of window B index default address. |
| `14` | `IDXB_DEF_M` | Middle byte of window B index default address. |
| `15` | `IDXB_DEF_H` | High byte of window B index default address. |
| `16` | `IDXB_LIM_L` | Low byte of window B index limit address. |
| `17` | `IDXB_LIM_M` | Middle byte of window B index limit address. |
| `18` | `IDXB_LIM_H` | High byte of window B index limit address. |
| `19` | `IDXB_STP_L` | Low byte of window B index step magnitude. |
| `1A` | `IDXB_STP_H` | High byte of window B index step magnitude. |
| `1B` | `IDXB_FLAGS` | Window B index flags. |
| `1C-1F` | Reserved | Reads as zero; writes are ignored. |
| `20` | `SPEED_L` | Low byte of applied/requested `PHI2` frequency in Hz. |
| `21` | `SPEED_M` | Middle byte of applied/requested `PHI2` frequency in Hz. |
| `22` | `SPEED_H` | High byte of applied/requested `PHI2` frequency in Hz. Writing this byte commits the staged speed change. |

## Index Flags

| Bit | Name | Description |
| --- | ---- | ----------- |
| 0 | `R_STP_ENA` | Step the active index after `IDX*_PORT` is read. |
| 1 | `W_STP_ENA` | Step the active index after `IDX*_PORT` is written. |
| 2 | `STP_DIR` | Step direction: `0` = forward, `1` = backward. |
| 3 | `WRAP_ENA` | Enable wrapping when the current address crosses the configured range. |
| 4 | `WRAP_IRQ` | Raise the window-specific wrap IRQ flag when wrapping occurs. |

Forward wrapping occurs when `current_addr >= limit_addr` and resets `current_addr` to `default_addr`. Backward wrapping occurs when `current_addr < default_addr` and resets `current_addr` to `limit_addr - 1`.

## Commands

Commands are requested by writing parameters to `CMD_PARAM1-3`, then writing the command id to `CMD_TRIGGER`. The command handler runs from the multicore FIFO path and sets `MIA_STAT_CMD_RUNNING` while draining queued commands.

| Command | Parameters | Description |
| ------- | ---------- | ----------- |
| `00` | none | Reset the index selected in window A to its default address. |
| `01` | none | Reset the index selected in window B to its default address. |
| `02` | `p1 = index id` | Reset the specified index to its default address. |
| `03` | `p1 = index id` | Copy the specified index current address to its default address. |
| `04` | `p1 = index id` | Copy the specified index current address to its limit address. |
| `05` | none | Reset all 256 indexes to their default addresses. |
| `06` | `p1 = index id` | Peek the specified index's current RAM byte into `IDXA_PORT` without stepping. |
| `07` | `p1 = index id` | Peek the specified index's current RAM byte into `IDXB_PORT` without stepping. |
| `10` | `p1 = source index`, `p2 = destination index`, `p3 = byte count` | Start a DMA copy inside MIA RAM. Source and destination indexes are not moved. If byte count is zero, DMA will copy bytes until it reached the index limit configures in the source index. A copy requested while another runs waits behind it, up to eight; each raises `IRQ_COMMAND` when it finishes, and `MIA_STAT_DMA_RUNNING` stays set until the last one has. |
| `11` | `p1 = source index`, `p2 = destination index`, `p3 = rows (0 = 256)` | Copy a rectangle inside MIA RAM. Each row is as long as the source index's limit minus its current address. After each row the source address advances by the source index's step and the destination by the destination index's step; a source step of 0 repeats the first row, for fills. Indexes are not moved. Queues behind a running copy like command `10`, marks every row dirty, and raises `IRQ_COMMAND` once, when the last row lands. |
| `30` | none | Pause 6502 execution by stopping `PHI2`. Once stopped, resume normally comes from the terminal with `exec resume`. |
| `42` | none | Force a full video refresh by marking every syncable video page dirty. |
| `43` | `p1 = video mode` | Update the `VIDEO_MODE` byte. |
| `50` | `p1 = input mode`, `p2 = 0`, `p3 = 0` | Request an input mode change: `0` = console, `1` = Wi-Fi. `2` is reserved for a later board's USB keyboard and is always unavailable. |
| `51` | `p1 = input probe`, `p2 = byte offset`, `p3 = 0` | Position an input probe: `0-7` = keyboard probes, `8-15` = consumer probes. |
| `52` | `p1 = delay low`, `p2 = delay high`, `p3 = 0` | Set the key-repeat initial delay in milliseconds (1-65535); `0` disables repeat. Cancels any active repeat. |
| `53` | `p1 = interval low`, `p2 = interval high`, `p3 = 0` | Set the key-repeat interval in milliseconds (1-65535); `0` is ignored. Cancels any active repeat. |
| `54` | `p1 = keyboard usage`, `p2 = enabled (0/1)`, `p3 = 0` | Mark one keyboard usage as repeat-eligible or not; other `p2` values are ignored. Runtime reset restores 400 ms delay, 60 ms interval, and Backspace, Delete, and the arrows as eligible. See `docs/input.md`. |
| `55` | none | Latch the 8-byte clock snapshot at `$11078`: milliseconds since runtime reset (4 bytes), the TI 60 Hz count modulo 5,184,000 (3 bytes), and version `1`. |
| `56` | `p1-p3 = TI value` (24-bit little-endian) | Set TI's 60 Hz count. Values at or above 5,184,000 are ignored; milliseconds are untouched. |
| `60` | none | Enable PWM audio, synchronizing live voice state from the audio RAM block. |
| `61` | none | Stop PWM audio and return the outputs to center. Audio RAM is preserved. |
| `62` | none | Stop audio, clear the audio RAM block, restore defaults, and reset audio indexes. |
| `63` | `p1 = voice mask` | `AUDIO_SEQ_LOAD`: reset each masked voice's sequencer cursor to its track base. Does not start playback. |
| `64` | `p1 = voice mask` | `AUDIO_SEQ_START`: start or resume each masked voice that has a track base and isn't running. |
| `65` | `p1 = voice mask` | `AUDIO_SEQ_STOP`: stop and gate off each masked voice, keeping its position for a later `64`. |
| `66` | `p1 = voice mask` | `AUDIO_VOICE_TAKE`: stop each masked voice's stream without touching its registers, so the program can drive it directly. |
| `67` | `p1 = voice mask` | `AUDIO_VOICE_RELEASE`: hand each masked voice back to its stream, catching up for the time it was taken. |
| `68` | `p1-p3 = track address` (24-bit little-endian) | `AUDIO_SEQ_SET_BASE0`: set voice 0's track base. Follow with `63` to start decoding from it. |
| `69` | `p1-p3 = track address` (24-bit little-endian) | `AUDIO_SEQ_SET_BASE1`: same, voice 1. |
| `6A` | `p1-p3 = track address` (24-bit little-endian) | `AUDIO_SEQ_SET_BASE2`: same, voice 2. |
| `6B` | `p1-p3 = track address` (24-bit little-endian) | `AUDIO_SEQ_SET_BASE3`: same, voice 3. |
| `70` | none | Initialize the physical SD card. |
| `71` | `SD_LBA` in SD control block | Read one 512-byte raw sector into the SD sector buffer. |
| `72` | `SD_LBA` and sector buffer | Write one 512-byte raw sector from the SD sector buffer. |
| `73` | none | Refresh/read SD card info fields. |
| `78` | none | Mount the FAT filesystem. Also resets the current directory to the root. |
| `79` | path buffer | Open a FAT directory cursor. Shared by the whole session - independent of any file handle. |
| `7A` | none | Read one directory entry into the directory-entry buffer. |
| `7B` | `SD_HANDLE_SELECT`, path buffer, `SD_OPEN_MODE` | Open one file for reading and/or writing on the selected handle slot (0-15). Fails with `ERROR_FS_HANDLE_ALREADY_OPEN` if that slot is already open. |
| `7C` | `SD_HANDLE_SELECT`, `SD_REQUEST_LEN` in SD control block | Read file bytes from the selected slot into the transfer buffer. |
| `7D` | `SD_HANDLE_SELECT` | Close the selected file handle slot. Does not touch the directory cursor. |
| `7E` | path buffer, `SD_DEST_ADDR`, `SD_REQUEST_LEN` | Load a file directly into MIA RAM. Uses its own file, independent of any handle slot. |
| `7F` | `SD_HANDLE_SELECT`, `SD_REQUEST_LEN` and transfer buffer | Write file bytes from the transfer buffer to the selected slot's open file. |
| `80` | `SD_HANDLE_SELECT` | Flush the selected slot's open file to the card. |
| `81` | `SD_HANDLE_SELECT`, `SD_FILE_POS` in SD control block | Seek the selected slot's open file. |
| `82` | path buffer | Stat a file or directory into the directory-entry buffer. |
| `83` | path buffer | Create a directory. |
| `84` | path buffer | Delete a file or empty directory. |
| `85` | path buffer and secondary path buffer | Rename or move a file or directory. |
| `86` | none | Query FAT free space into the SD control block. |
| `87` | path buffer, `SD_DEST_ADDR`, `SD_TRANSFER_LEN`, `SD_OPEN_MODE` | Save bytes from MIA RAM to a file in chunks. |
| `88` | path buffer | Change the current directory (`f_chdir`). Persists, per mounted volume, until the next `78`/`FS_MOUNT`. |
| `89` | `SD_HANDLE_SELECT` | Refresh `SD_FILE_SIZE` and `SD_FILE_POS` for the selected slot's open file. Does not flush or move the position. |
| `8A` | path buffer, `SD_DEST_ADDR`, `SD_TRANSFER_LEN`, `SD_PART_*` | Load part of a file into MIA RAM: one run of bytes, or a rectangle of rows. Uses its own file, independent of any handle slot. See `docs/sd.md`. |

Every file handle command above (`7B`, `7C`, `7D`, `7F`, `80`, `81`, `89`) acts on
whichever of MIA's 16 independent handle slots `SD_HANDLE_SELECT` currently
names - there is no single "the open file" any more, and up to 16 files can
be open at once. See `docs/sd.md`/`docs/sd-programmer-guide.md` for the full
protocol.

Unassigned command ids report `ERROR_CMD_UNKNOWN`.

## USB Console

MIA's USB port is a serial console (USB stdio; UART stdio is off). Open it with
any terminal program; over USB the baud rate setting does not matter. MIA waits
two seconds after power-on, prints its startup messages, then a line such as
`MIA v0.1.0-alpha.4 (commit 5ea8a3c) ready, ROM 0.1.0. Type 'help' for commands.`
and the `> ` prompt. The line names the firmware's release, or `dev` for a
build of your own (with `with local changes` after the commit when the build
had uncommitted changes), and the version of the ROM it carries; `status`
shows both too. Commands are
lowercase words with space-separated arguments. A line holds up to 79
characters, and Backspace edits it.

| Command | What it does |
| ------- | ------------ |
| `help` or `?` | List the commands. |
| `status [subsystem]` | Print the dashboard, or one subsystem's detail (next table). |
| `errors list` | Print the queued error codes with their names (see [Errors](#errors)). |
| `errors clear` | Empty the error queue. |
| `speed` | Print the applied `PHI2` frequency. |
| `speed HZ` | Request a `PHI2` frequency, a decimal number in Hz, as a write to `SPEED_L/M/H` would (see [PHI2 Speed Control](#phi2-speed-control)). `status speed` shows the value applied. |
| `wifi` or `wifi status` | Print a short Wi-Fi summary; `status wifi` has the detail. |
| `wifi connect` | Join the network from the settings read at boot (`WIFI.CFG`, else the build), up to three attempts. |
| `wifi connect SSID [PASSWORD]` | Join a network until the next boot, without touching `WIFI.CFG`; up to three attempts, a wrong password stops at once. |
| `wifi ap` | Start the access point from the settings read at boot, when they use `mode = ap`. |
| `wifi ap SSID [PASSWORD]` | Start an access point at `192.168.4.1` until the next boot. Clients need a static address in `192.168.4.x`. |
| `wifi off` | Turn Wi-Fi off until the next boot. |
| `input` or `input status` | Print the input summary. |
| `input console` | Send terminal key presses to the text FIFO until `Ctrl+Q` (see [docs/input.md](docs/input.md#key-codes)). |
| `input wifi` | Hand input to the Wi-Fi input client on UDP port `6503`. |
| `audio [status\|enable\|stop\|reset\|meter\|seq ...]` | Audio diagnostics during bring-up; see [docs/audio.md](docs/audio.md#terminal-diagnostics). |
| `sd [status\|init\|mount]` | SD and FAT diagnostics; see [docs/sd.md](docs/sd.md#terminal-diagnostics). |
| `exec` or `exec status` | Print whether `PHI2` is running or paused. |
| `exec pause` / `exec resume` | Stop or restart `PHI2`. |
| `dump regs\|idx [id]\|ram ADDR LEN [FILE]\|all [FILE]` | Print raw MIA state, or write it to a file on the SD card; see [docs/diagnostics.md](docs/diagnostics.md). |
| `trace [clear]` | Print the bus event trace. Only the diagnostic build (`make diag`) has it; see [docs/diagnostics.md](docs/diagnostics.md#bus-event-trace). |
| `monitor` | Enter the MIA RAM monitor ([below](#monitor)). |
| `quit` | Reboot the Pico into BOOTSEL mode, ready for a new firmware image. |

An SSID or password given on the command line cannot contain spaces.

`status` alone, `status summary` and `status all` print a compact dashboard.
Use `status <subsystem>` for deeper diagnostics:

| Command | Description |
| ------- | ----------- |
| `status video` | Video UDP/session, frame response, dirty maps, and repair/NACK state. |
| `status input` | Active input source, Wi-Fi input client, device flags, event flags/masks/acks, mouse, and gamepads. |
| `status audio` | PWM audio state, pins, register block, queue state, and voice register dump. |
| `status sd` or `status fs` | SD/FAT state, pins, memory ranges, indexes, and last result. |
| `status wifi` | Wi-Fi mode, SSID, where the boot settings came from, IP/netif details, and last Wi-Fi error. |
| `status irq` | IRQ status, mask, enabled pending sources, set requests, and line state. |
| `status speed` | Applied/requested/staged `PHI2` speed and pending speed-change state. |
| `status exec` | Whether `PHI2` is running or paused. |
| `status mem` or `status memory` | RAM/register summary and selected index descriptors. |
| `status index [id]` | Selected index descriptors, or one explicit index id. |
| `status errors` | Error queue contents, as `errors list`. |
| `status ctx` | `MIA_CTX` stack depth and the saved entries (see [Context stack](#context-stack)). |
| `status pio [clear]` | Bus PIO stall and underrun flags, FIFO levels and program counters; `clear` resets the sticky flags. |
| `status sys [clear]` | Resource use: flash, SRAM, heap, stack peaks, clock, temperature, Wi-Fi signal, reset reason, core 0's time per part of its loop and core 1's FIFO peak (busy % in the diagnostic build); `clear` resets the peaks. See [docs/diagnostics.md](docs/diagnostics.md#resource-use). |

A 6502 program can also issue command `30` to pause itself at a diagnostic
point; once paused, the terminal normally performs the resume.

### Monitor

`monitor` switches the prompt to `MON> `. The monitor works on MIA's 256 KiB
of RAM (`$00000-$3FFFF`), not on the 6502's own address space. Numbers are
hex, with or without `$`, and the commands are case-insensitive.

| Command | What it does |
| ------- | ------------ |
| `m [ADDR [LEN]]` | Dump LEN bytes (default 128) as hex and ASCII. Without ADDR, continue after the last dump. |
| `u [ADDR [COUNT]]` | Disassemble COUNT 65C02 instructions (default 16). Without ADDR, continue after the last listing. |
| `e ADDR BYTE...` | Write the bytes from ADDR on. A write into video memory goes out in the next client update. |
| `?` or `help` | List the monitor commands. |
| `quit` | Return to the `> ` prompt. |

## IRQ Status

`IRQ_STATUS & IRQ_MASK` controls the physical active-low `IRQB` line. If any enabled flag is set, MIA also sets bit 15 (`IRQ_TRIGGERED`) and drives `IRQB` low. If no enabled flags are pending, bit 15 is cleared and `IRQB` is released high.

| Bit | Name | Description |
| --- | ---- | ----------- |
| 0 | `IRQ_ERROR` | An error was pushed into the error queue. |
| 1 | `IRQ_IDXA_WRAPPED` | The active index in window A wrapped and its `WRAP_IRQ` flag was enabled. |
| 2 | `IRQ_IDXB_WRAPPED` | The active index in window B wrapped and its `WRAP_IRQ` flag was enabled. |
| 3 | `IRQ_COMMAND` | Command handler completed; asynchronous commands may raise it again on actual completion. |
| 4 | `IRQ_SPEED_CHANGED` | A requested `PHI2` speed change was applied. |
| 5 | `IRQ_VIDEO_FRAME_REQUEST` | Video client update request accepted. |
| 6 | `IRQ_VIDEO_FRAME_SENT` | Initial video response send completed. |
| 7 | `IRQ_VIDEO_FRAME_ACKED` | Video client acknowledged the response. |
| 8 | `IRQ_INPUT_KEYBOARD` | Enabled keyboard, consumer, or text input event pending. |
| 9 | `IRQ_INPUT_MOUSE` | Enabled mouse input event pending. |
| 10 | `IRQ_INPUT_GAMEPAD` | Enabled gamepad input event pending. |
| 11 | `IRQ_SD_DONE` | An SD/FS command completed successfully. |
| 12 | `IRQ_SD_ERROR` | An SD/FS command failed. |
| 13 | `IRQ_FS_EVENT` | A filesystem command completed. |
| 14 | `IRQ_AUDIO_SEQ_DONE` | A sequenced voice's track finished: it reached `END`, an unrecognized opcode, or its decode/catch-up budget. See `docs/audio-sequencer.md`. |
| 15 | `IRQ_TRIGGERED` | Aggregate state maintained by MIA when any masked IRQ flag is pending. |

## Status

| Bit | Name | Description |
| --- | ---- | ----------- |
| 0 | `MIA_STAT_MASTER_MODE` | `0` = loader mode, `1` = normal mode. |
| 1 | `MIA_STAT_ERRORS` | Error queue contains at least one error. |
| 2 | `MIA_STAT_CMD_RUNNING` | Command handler is executing queued commands. |
| 3 | `MIA_STAT_DMA_RUNNING` | MIA RAM DMA copy is in progress. |
| 4 | `MIA_STAT_SPEED_CHANGING` | A `PHI2` speed change has been requested and not yet applied. |
| 5 | `MIA_STAT_VIDEO_FRAME_REQUESTED` | Video client update request accepted; ACK not received yet. |
| 6 | `MIA_STAT_VIDEO_FRAME_SENT` | Initial video response send finished; ACK may still be pending. |
| 7 | `MIA_STAT_EXEC_PAUSED` | `PHI2` is stopped by the exec pause control. |
| 8 | `MIA_STAT_AUDIO_ACTIVE` | PWM audio IRQ is running. |
| 9 | `MIA_STAT_SD_PRESENT` | SD card initialized successfully. This is not a physical socket-detect bit. |
| 10 | `MIA_STAT_SD_BUSY` | SD/FS command is in progress. |
| 11 | `MIA_STAT_FS_MOUNTED` | FAT filesystem is mounted. |

## Errors

Errors are stored in a 16-entry ring buffer. Reading `$FFEC` pulls one error into `ERROR_L`; when the queue becomes empty, `MIA_STAT_ERRORS` is cleared. If the queue fills, MIA keeps error reporting non-blocking by discarding the oldest unread entry and queuing `ERROR_QUEUE_OVERFLOW`. Errors queued during boot stay queued for the 6502; a reset request empties the queue and queues again the init errors of Wi-Fi, video and input UDP, so each boot reports them once.

| Code | Name | Description |
| ---- | ---- | ----------- |
| `01` | `ERROR_MIA_CANNOT_ALLOCATE_RAM` | Reserved/startup RAM allocation failure code. Current RAM is statically allocated, so this should not normally occur. |
| `02` | `ERROR_QUEUE_OVERFLOW` | Error queue overwrote one or more unread errors. |
| `10` | `ERROR_DMA_SIZE_ZERO` | DMA copy requested with a byte count of zero. |
| `11` | `ERROR_DMA_SRC_WILL_OVERFLOW` | DMA source range would exceed the 256 KiB MIA RAM region. |
| `12` | `ERROR_DMA_TGT_WILL_OVERFLOW` | DMA destination range would exceed the 256 KiB MIA RAM region. |
| `13` | `ERROR_DMA_QUEUE_FULL` | A copy could not wait behind the running one: eight were already waiting. |
| `20` | `ERROR_CMD_QUEUE_FULL` | Command trigger could not be queued for core 0. |
| `21` | `ERROR_CMD_UNKNOWN` | Unknown command id. |
| `22` | `ERROR_CTX_OVERFLOW` | `MIA_CTX` push with the context stack already four deep. Nothing was saved. |
| `23` | `ERROR_CTX_UNDERFLOW` | `MIA_CTX` pop with nothing saved. Nothing changed. |
| `30` | `ERROR_WIFI_INIT_FAILED` | CYW43/Wi-Fi chip initialization failed. |
| `31` | `ERROR_WIFI_CONNECT_FAILED` | STA connection failed. |
| `40` | `ERROR_VIDEO_UDP_ALLOC_FAILED` | Video UDP PCB allocation failed. |
| `41` | `ERROR_VIDEO_UDP_BIND_FAILED` | Video UDP bind failed. |
| `50` | `ERROR_INPUT_MODE_UNAVAILABLE` | Requested input mode is unknown, reserved (`2`), or not available right now (Wi-Fi without its listener). |
| `51` | `ERROR_INPUT_PROBE_INVALID` | Requested input probe id is invalid. |
| `52` | `ERROR_INPUT_UDP_ALLOC_FAILED` | Input UDP PCB allocation failed. |
| `53` | `ERROR_INPUT_UDP_BIND_FAILED` | Input UDP bind failed. |
| `60` | `ERROR_AUDIO_QUEUE_OVERFLOW` | Live audio register writes outran the audio IRQ queue; the IRQ resynchronized from RAM. |
| `70` | `ERROR_SD_BUSY` | A new SD/FS request was made while another request was running. |
| `71` | `ERROR_SD_INIT_FAILED` | SD card initialization failed. |
| `72` | `ERROR_SD_NOT_READY` | Raw SD command requested before initialization. |
| `73` | `ERROR_SD_READ_FAILED` | Raw SD sector read failed. |
| `74` | `ERROR_SD_WRITE_FAILED` | Raw SD sector write failed. |
| `78` | `ERROR_FS_MOUNT_FAILED` | FAT filesystem mount failed. |
| `79` | `ERROR_FS_OPEN_FAILED` | FAT file open failed. |
| `7A` | `ERROR_FS_READ_FAILED` | FAT file read or load failed. |
| `7B` | `ERROR_FS_CLOSE_FAILED` | FAT file close failed. |
| `7C` | `ERROR_FS_DIR_FAILED` | FAT directory operation failed. |
| `7D` | `ERROR_FS_INVALID_REQUEST` | SD/FS request parameters are invalid. |
| `7E` | `ERROR_FS_NO_FILE_OPEN` | File I/O was requested with no open file. |
| `7F` | `ERROR_FS_WRITE_FAILED` | FAT file write failed. |
| `80` | `ERROR_FS_SEEK_FAILED` | FAT file seek failed. |
| `81` | `ERROR_FS_SYNC_FAILED` | FAT file sync failed. |
| `82` | `ERROR_FS_STAT_FAILED` | FAT stat failed. |
| `83` | `ERROR_FS_MKDIR_FAILED` | FAT mkdir failed. |
| `84` | `ERROR_FS_DELETE_FAILED` | FAT delete failed. |
| `85` | `ERROR_FS_RENAME_FAILED` | FAT rename failed. |
| `86` | `ERROR_FS_FREE_FAILED` | FAT free-space query failed. |
| `87` | `ERROR_FS_HANDLE_ALREADY_OPEN` | `FS_OPEN` requested on a handle slot that is already open. |
| `88` | `ERROR_FS_INVALID_HANDLE` | `SD_HANDLE_SELECT` names a slot outside the supported range. |

## PHI2 Speed Control

The `SPEED_L/M/H` config registers hold the desired 24-bit `PHI2` frequency in Hz. Writes are staged byte by byte; writing `SPEED_H` commits the request. `mia_service()` later clamps the requested value to the supported range, chooses the required Pico system clock, applies the PIO divider to the write/read/action state machines, clears `MIA_STAT_SPEED_CHANGING`, and raises `IRQ_SPEED_CHANGED`. Reading `SPEED_L/M/H` returns the applied frequency after clamping.

The MIA default `PHI2` speed is `1.2 MHz`.

Supported requests are currently clamped to `1 Hz` through `8 MHz`.

On Pico 2 W, the default Pico system clock is `150 MHz`. With that normal `clk_sys`, the unchanged PIO timing program can generate about `72 Hz` through `4.6875 MHz` by changing only the PIO divider. Requests below `72 Hz` slow `clk_sys`, which also slows the CPU, DMA scheduling, timers, USB/debug behavior, and any non-bus MIA work; this may affect operations outside the bus timing path. Requests above `4.6875 MHz` overclock `clk_sys` to `256 MHz` so the same 32-cycle PIO period can reach up to `8 MHz`; this may increase heat, power use, or timing instability on the Pico.

| `PHI2` | Pico `clk_sys` |
| ------ | -------------- |
| up to `4.6875 MHz` | `150 MHz`, the RP2350's rated clock |
| `4.6875-8 MHz` | overclocked to `256 MHz` |

## GPIO Mapping

| GPIO | Signal | Direction | Description |
| ---- | ------ | --------- | ----------- |
| 0 | `SD_MISO` | Input | SD SPI MISO by default. |
| 1 | `SD_CS` | Output | SD SPI chip select by default. |
| 2 | `SD_SCK` | Output | SD SPI clock by default. |
| 3 | `SD_MOSI` | Output | SD SPI MOSI by default. |
| 4 | `AUDIO_L` | Output | Left PWM audio output by default. |
| 5 | `AUDIO_R` | Output | Right PWM audio output by default. |
| 6 | `MIA_CS` | Input | Chip select sampled by PIO. |
| 7 | `MIA_RWB` | Input | 6502 read/write line sampled by PIO. |
| 8-15 | `D0-D7` | Bidirectional | 6502 data bus. Direction is controlled by the CS/RWB PIO program. |
| 16-20 | `A0-A4` | Input | Low address bits used to select one of the 32 MIA registers. |
| 21 | `CPU_PHI2` | Output | 6502 `PHI2` clock generated by the write PIO program. |
| 22 | `CPU_IRQB` | Output | Active-low IRQ output to the 6502. |
| 26 | `CPU_RESB` | Output | Active-low reset output to the 6502. |
| 27 | `MIA_RESETB` | Input | Active-low reset request into MIA. |
| 28 | `AUDIO_IRQ_TIMER` | PWM timer | PWM slice used for the audio sample interrupt; not driven as an audio output. |

## Install a release

The [releases](https://github.com/fran150/clementina-mia/releases) attach
`mia.uf2`, the firmware, `mia-diag.uf2`, the diagnostic build with the bus
event trace, and `SHA256SUMS`. Hold the Pico's BOOTSEL button while plugging
it in, then copy `mia.uf2` to the `RP2350` drive that appears; or, with
`picotool`, run `picotool load mia.uf2 -f`. Release images hold no Wi-Fi
credentials: put them in `WIFI.CFG` on the SD card (see
[Wi-Fi setup](#wi-fi-setup)).

## Build and Flash

The firmware builds with the Pico SDK 2.2.0, the Arm GNU toolchain
(`arm-none-eabi-gcc`) and CMake 3.13 or later; `make flash` also needs
`picotool`. `setup_dev.sh` checks for them. Point `PICO_SDK_PATH` at the SDK:
when it is unset, `CMakeLists.txt` falls back to the hard-coded path
`/Users/fran150/.pico-sdk/sdk/2.2.0`.

The build converts three binary files into C and embeds them: `kernel.bin`
from the repository root (the ROM image built by `clementina-rom`), the
character set `charsets/<MIA_CHARSET>.bin`, and the default palette
`palettes/<MIA_PALETTE>.palette.bin`.

| Target | What it does |
| ------ | ------------ |
| `make` or `make build` | Configure into `build/` and compile. The firmware image is `build/mia.uf2`. |
| `make release` | The same with `CMAKE_BUILD_TYPE=Release`. |
| `make flash` | Build, then load `build/mia.uf2` with `picotool load -f`, which reboots a running MIA into BOOTSEL first. |
| `make diag` | Build the diagnostic firmware into `build-diag/`: normal firmware plus the bus event trace (see [docs/diagnostics.md](docs/diagnostics.md#bus-event-trace)). |
| `make flash-diag` | Build the diagnostic firmware and load `build-diag/mia.uf2`. |
| `make clean` | Delete `build/` and `build-diag/`, including the CMake caches. |

### Build options

Most options are environment variables. CMake reads them each time it
configures, and `make build` configures every time, so give them on the
command line:

```sh
MIA_INPUT_DEFAULT_MODE=console make build
```

`PICO_BOARD`, `MIA_CHARSET` and `MIA_PALETTE` are CMake cache variables
instead. Set them once with `cmake -B build -DMIA_CHARSET=openroms`; the value
stays in `build/CMakeCache.txt` for later `make build` runs until you change it
or run `make clean`.

| Option | Kind | Default | What it sets |
| ------ | ---- | ------- | ------------ |
| `PICO_SDK_PATH` | environment | see above | Where the Pico SDK is. |
| `PICO_BOARD` | CMake | `pico2_w` | The Pico SDK board. |
| `MIA_CHARSET` | CMake | `clascii` | The character set to embed, `charsets/<name>.bin`. `openroms` is the other one in the repository. |
| `MIA_PALETTE` | CMake | `clementina-text` | The default palette to embed, `palettes/<name>.palette.bin`. |
| `MIA_WIFI_SSID`, `MIA_WIFI_PASSWORD`, `MIA_WIFI_MODE` | environment | none, so Wi-Fi off | The Wi-Fi settings used when `WIFI.CFG` is missing or broken; see [Wi-Fi setup](#wi-fi-setup). |
| `MIA_VIDEO_UDP_PORT` | environment | `6502` | The video UDP port. |
| `MIA_INPUT_UDP_PORT` | environment | `6503` | The Wi-Fi input UDP port. |
| `MIA_INPUT_DEFAULT_MODE` | environment | `wifi` | The input mode at boot, `wifi` or `console`. |
| `MIA_DIAG` | CMake | `OFF` | `ON` adds the bus event trace; `make diag` sets it. |
| `MIA_VERSION` | environment | `dev` | The version the firmware reports. The release workflow sets it to the release tag. |
| `MIA_AUDIO_L_PIN`, `MIA_AUDIO_R_PIN`, `MIA_AUDIO_IRQ_PIN` | environment | `4`, `5`, `28` | The audio GPIOs; see [docs/audio.md](docs/audio.md). |
| `MIA_SD_SPI_INSTANCE`, `MIA_SD_MISO_PIN`, `MIA_SD_CS_PIN`, `MIA_SD_SCK_PIN`, `MIA_SD_MOSI_PIN`, `MIA_SD_SPI_FAST_BAUD`, `MIA_SD_SERVICE_BUDGET_US`, `MIA_SD_WAIT_SERVICE_AFTER_US` | environment | `SPI0` on GPIO 0-3 | SD wiring and timing; see [docs/sd.md](docs/sd.md). |

## License

GPLv3. See [LICENSE](LICENSE).
