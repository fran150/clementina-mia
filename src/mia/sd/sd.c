#include "sd/sd.h"

#include <stdio.h>
#include <string.h>

#include "ff.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/stdlib.h"

#include "etc/err.h"
#include "etc/status.h"
#include "irq/irq.h"
#include "mem/indexes.h"
#include "audio/audio.h"
#include "mem/mem.h"
#include "sys/sysmon.h"
#include "video/video_dirty.h"

#ifndef MIA_SD_SPI_SLOW_BAUD
#define MIA_SD_SPI_SLOW_BAUD 400000u
#endif

#ifndef MIA_SD_SPI_FAST_BAUD
#define MIA_SD_SPI_FAST_BAUD 12000000u
#endif

#ifndef MIA_SD_SPI_INSTANCE
#define MIA_SD_SPI_INSTANCE 0
#endif

#ifndef MIA_SD_MISO_PIN
#define MIA_SD_MISO_PIN 0
#endif

#ifndef MIA_SD_CS_PIN
#define MIA_SD_CS_PIN 1
#endif

#ifndef MIA_SD_SCK_PIN
#define MIA_SD_SCK_PIN 2
#endif

#ifndef MIA_SD_MOSI_PIN
#define MIA_SD_MOSI_PIN 3
#endif

#if MIA_SD_SPI_INSTANCE == 0
#define MIA_SD_SPI_PORT spi0
#else
#define MIA_SD_SPI_PORT spi1
#endif

#define SD_CMD0_GO_IDLE_STATE 0u
#define SD_CMD8_SEND_IF_COND 8u
#define SD_CMD9_SEND_CSD 9u
#define SD_CMD13_SEND_STATUS 13u
#define SD_CMD16_SET_BLOCKLEN 16u
#define SD_CMD17_READ_SINGLE_BLOCK 17u
#define SD_CMD24_WRITE_BLOCK 24u
#define SD_CMD55_APP_CMD 55u
#define SD_CMD58_READ_OCR 58u
#define SD_ACMD41_SD_SEND_OP_COND 41u

#define SD_DATA_TOKEN 0xFEu
#define SD_WRITE_ACCEPTED 0x05u
#define SD_JOB_CHUNK_SIZE 512u

// GO_IDLE_STATE attempts per card initialization, and whole initializations
// per mia_sd_card_init call. A reboot can leave the card in the middle of a
// command or a data block (see sd_go_idle), so the first CMD0 may miss.
#define SD_CMD0_ATTEMPTS 8u
#define SD_INIT_ATTEMPTS 2u
// Bytes clocked with the card selected before a retried CMD0: a whole data
// block (token, 512 bytes, CRC) plus margin, so a block the card was still
// sending when the MIA rebooted runs out.
#define SD_FLUSH_BYTES 600u

#ifndef MIA_SD_SERVICE_BUDGET_US
#define MIA_SD_SERVICE_BUDGET_US 1000u
#endif

// How long a card wait spins before it starts running the wait service.
#ifndef MIA_SD_WAIT_SERVICE_AFTER_US
#define MIA_SD_WAIT_SERVICE_AFTER_US 1000u
#endif

typedef enum {
    sd_request_none = 0,
    sd_request_init = MIA_CMD_SD_INIT,
    sd_request_read_sector = MIA_CMD_SD_READ_SECTOR,
    sd_request_write_sector = MIA_CMD_SD_WRITE_SECTOR,
    sd_request_get_info = MIA_CMD_SD_GET_INFO,
    sd_request_mount = MIA_CMD_FS_MOUNT,
    sd_request_opendir = MIA_CMD_FS_OPENDIR,
    sd_request_readdir = MIA_CMD_FS_READDIR,
    sd_request_open = MIA_CMD_FS_OPEN,
    sd_request_read = MIA_CMD_FS_READ,
    sd_request_close = MIA_CMD_FS_CLOSE,
    sd_request_load = MIA_CMD_FS_LOAD_TO_MIA_RAM,
    sd_request_write = MIA_CMD_FS_WRITE,
    sd_request_sync = MIA_CMD_FS_SYNC,
    sd_request_file_info = MIA_CMD_FS_FILE_INFO,
    sd_request_seek = MIA_CMD_FS_SEEK,
    sd_request_stat = MIA_CMD_FS_STAT,
    sd_request_mkdir = MIA_CMD_FS_MKDIR,
    sd_request_delete = MIA_CMD_FS_DELETE,
    sd_request_rename = MIA_CMD_FS_RENAME,
    sd_request_get_free = MIA_CMD_FS_GET_FREE,
    sd_request_save = MIA_CMD_FS_SAVE_FROM_MIA_RAM,
    sd_request_chdir = MIA_CMD_FS_CHDIR,
    sd_request_load_part = MIA_CMD_FS_LOAD_PART,
} sd_request_t;

typedef enum {
    sd_job_none = 0,
    sd_job_load,
    sd_job_save,
    sd_job_load_part,
} sd_job_type_t;

typedef struct {
    sd_job_type_t type;
    FIL file;
    uint32_t addr;
    uint32_t limit;
    uint32_t total;
    // FS_LOAD_PART: addr is the current row's start in MIA RAM and limit the
    // bytes per row; row_done counts into the current row.
    uint32_t rows_left;
    uint32_t row_done;
    uint32_t file_pos;
    uint32_t file_stride;
    uint32_t ram_stride;
} sd_job_state_t;

static volatile uint8_t sd_pending_request;
static volatile bool sd_request_pending;
// A 6502 command was dropped while this one was pending or running.
static volatile bool sd_dropped;

static bool sd_spi_ready;
static bool sd_initialized;
static bool sd_mounted;
// Per-handle file state, indexed by slot (0..MIA_SD_MAX_HANDLES-1). BASIC-visible
// file numbers map directly onto these slots - see MIA_SD_CONTROL_HANDLE_SELECT
// in sd.h. Size/position/EOF are never cached: f_size()/f_tell()/f_eof() read
// them live off the slot's own FIL, same as the single-handle code did.
static bool sd_file_open[MIA_SD_MAX_HANDLES];
static uint8_t sd_current_open_mode[MIA_SD_MAX_HANDLES];
static FIL sd_file[MIA_SD_MAX_HANDLES];
static bool sd_dir_open;
static bool sd_eof;
static uint8_t sd_last_error;
static uint8_t sd_last_fatfs_result;
static uint8_t sd_type;
static uint32_t sd_sectors;
// Why the last card initialization failed (NULL when it worked) and the
// card's answer at that step, for `status sd`.
static const char *sd_init_failure;
static uint8_t sd_init_failure_response;
// Mount and sector-read history since boot, for `status sd`.
static uint32_t sd_mount_ok_count;
static uint32_t sd_mount_fail_count;
static uint32_t sd_mount_retry_count;
static uint8_t sd_mount_first_result;   // FRESULT of the first try, last mount
static uint8_t sd_mount_last_result;    // FRESULT the last mount ended with
static uint32_t sd_read_fail_count;
static uint32_t sd_read_fail_lba;
static uint8_t sd_read_fail_response;   // CMD17 R1, 0xFF = no answer
static uint8_t sd_read_fail_token;      // last byte seen instead of the data token
// Last byte sd_read_token_data saw when it gave up.
static uint8_t sd_token_seen;

static FATFS sd_fatfs;
static DIR sd_dir;
static sd_job_state_t sd_job;
static uint8_t sd_job_buffer[SD_JOB_CHUNK_SIZE];

static void (*sd_wait_service)(void);
// True only while mia_sd_service runs a request or job step, or a console
// file write runs (mia_sd_console_*), so the boot-time WIFI.CFG read and a
// reset's card access never run the wait service.
static bool sd_wait_service_allowed;

// The wait service runs Wi-Fi and video, which need as much stack as they get
// in the main loop, and a card wait can happen deep inside FatFs. Core 0's own
// stack is 4 KB, so the service gets a separate 4 KB stack instead of running
// on top of the SD calls. Interrupts taken meanwhile also use it.
#define SD_WAIT_SERVICE_STACK_SIZE 4096u
static uint64_t sd_wait_service_stack[SD_WAIT_SERVICE_STACK_SIZE / sizeof(uint64_t)];

static void sd_configure_indexes(void);
static void sd_configure_index(uint8_t index_id, uint32_t start, uint32_t length);
static void sd_publish_state(void);
static void sd_finish(bool ok, uint8_t error, FRESULT fatfs_result, bool fs_event);
static void sd_set_busy(bool busy);
static void sd_service_job(void);
static void sd_service_request(void);
static void sd_update_file_position(uint8_t slot);
static bool sd_card_answers(void);

// Reads SD_HANDLE_SELECT and validates it against MIA_SD_MAX_HANDLES. Returns
// false (leaving *out_slot untouched) when the selected value is out of range,
// so callers can fail the command with ERROR_FS_INVALID_HANDLE.
static bool sd_require_valid_handle(uint8_t *out_slot) {
    uint8_t slot = mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_HANDLE_SELECT];
    if (slot >= MIA_SD_MAX_HANDLES) {
        return false;
    }
    *out_slot = slot;
    return true;
}

static uint16_t sd_read_u16(uint32_t offset) {
    return (uint16_t)mem[offset] | ((uint16_t)mem[offset + 1u] << 8);
}

static uint32_t sd_read_u24(uint32_t offset) {
    return (uint32_t)mem[offset] |
           ((uint32_t)mem[offset + 1u] << 8) |
           ((uint32_t)mem[offset + 2u] << 16);
}

static uint32_t sd_read_u32(uint32_t offset) {
    return (uint32_t)mem[offset] |
           ((uint32_t)mem[offset + 1u] << 8) |
           ((uint32_t)mem[offset + 2u] << 16) |
           ((uint32_t)mem[offset + 3u] << 24);
}

static void sd_write_u16(uint32_t offset, uint16_t value) {
    mem[offset] = (uint8_t)value;
    mem[offset + 1u] = (uint8_t)(value >> 8);
}

static void sd_write_u32(uint32_t offset, uint32_t value) {
    mem[offset] = (uint8_t)value;
    mem[offset + 1u] = (uint8_t)(value >> 8);
    mem[offset + 2u] = (uint8_t)(value >> 16);
    mem[offset + 3u] = (uint8_t)(value >> 24);
}

static uint8_t sd_xfer(uint8_t value) {
    uint8_t in;
    spi_write_read_blocking(MIA_SD_SPI_PORT, &value, &in, 1);
    return in;
}

static void sd_select(void) {
    gpio_put(MIA_SD_CS_PIN, false);
    (void)sd_xfer(0xFFu);
}

static void sd_deselect(void) {
    gpio_put(MIA_SD_CS_PIN, true);
    (void)sd_xfer(0xFFu);
}

// Calls fn with the stack pointer set to top and the stack limit, which faults
// on overflow, set to bottom, then restores both. Arguments arrive in r0-r2;
// fn preserves r4 and r5, which hold the old limit and stack pointer. r6 is
// pushed only to keep the stack 8-byte aligned.
static void __attribute__((naked, noinline)) sd_call_on_stack(__unused void (*fn)(void),
                                                               __unused uintptr_t bottom,
                                                               __unused uintptr_t top) {
    __asm volatile(
        "push {r4, r5, r6, lr}\n"
        "mrs r4, msplim\n"
        "mov r5, sp\n"
        "msr msplim, r1\n"
        "mov sp, r2\n"
        "blx r0\n"
        "mov sp, r5\n"
        "msr msplim, r4\n"
        "pop {r4, r5, r6, pc}\n");
}

// Called on each pass of a loop that polls the card. Once the wait has lasted
// MIA_SD_WAIT_SERVICE_AFTER_US, runs the wait service so a slow card (a write's
// busy time can reach a second) does not stall the rest of core 0. Short waits
// never run it. Returns true when it ran.
static bool sd_wait_idle(absolute_time_t started) {
    if (!sd_wait_service_allowed || sd_wait_service == NULL ||
        absolute_time_diff_us(started, get_absolute_time()) < MIA_SD_WAIT_SERVICE_AFTER_US) {
        tight_loop_contents();
        return false;
    }

    // Disallowed while it runs, so nothing it calls can start it again.
    sd_wait_service_allowed = false;
    sd_call_on_stack(sd_wait_service, (uintptr_t)sd_wait_service_stack,
                     (uintptr_t)sd_wait_service_stack + sizeof(sd_wait_service_stack));
    sd_wait_service_allowed = true;
    return true;
}

static bool sd_wait_ready(uint32_t timeout_ms) {
    absolute_time_t started = get_absolute_time();
    absolute_time_t deadline = delayed_by_ms(started, timeout_ms);
    // Polls once more after the deadline, so a wait service that ran past it
    // cannot fail a card that became ready meanwhile.
    while (true) {
        if (sd_xfer(0xFFu) == 0xFFu) {
            return true;
        }
        if (time_reached(deadline)) {
            return false;
        }
        (void)sd_wait_idle(started);
    }
}

static uint8_t sd_command(uint8_t cmd, uint32_t arg, uint8_t crc) {
    if (!sd_wait_ready(500)) {
        return 0xFFu;
    }

    uint8_t packet[6] = {
        (uint8_t)(0x40u | cmd),
        (uint8_t)(arg >> 24),
        (uint8_t)(arg >> 16),
        (uint8_t)(arg >> 8),
        (uint8_t)arg,
        crc,
    };

    spi_write_blocking(MIA_SD_SPI_PORT, packet, sizeof(packet));

    for (uint8_t i = 0; i < 10u; i++) {
        uint8_t response = sd_xfer(0xFFu);
        if ((response & 0x80u) == 0) {
            return response;
        }
    }

    return 0xFFu;
}

static bool sd_read_token_data(uint8_t *buffer, uint32_t len, uint32_t timeout_ms) {
    absolute_time_t started = get_absolute_time();
    absolute_time_t deadline = delayed_by_ms(started, timeout_ms);
    uint8_t token;

    while (true) {
        token = sd_xfer(0xFFu);
        sd_token_seen = token;
        if (token == SD_DATA_TOKEN) {
            spi_read_blocking(MIA_SD_SPI_PORT, 0xFFu, buffer, len);
            (void)sd_xfer(0xFFu);
            (void)sd_xfer(0xFFu);
            return true;
        }
        if (token != 0xFFu || time_reached(deadline)) {
            return false;
        }
        (void)sd_wait_idle(started);
    }
}

static bool sd_read_csd(uint8_t csd[16]) {
    bool ok = false;

    sd_select();
    uint8_t response = sd_command(SD_CMD9_SEND_CSD, 0, 0xFFu);
    if (response == 0) {
        ok = sd_read_token_data(csd, 16u, 500);
    }
    sd_deselect();

    return ok;
}

static uint32_t sd_decode_csd_sector_count(const uint8_t csd[16]) {
    uint8_t csd_structure = csd[0] >> 6;

    if (csd_structure == 1u) {
        uint32_t c_size = ((uint32_t)(csd[7] & 0x3Fu) << 16) |
                          ((uint32_t)csd[8] << 8) |
                          (uint32_t)csd[9];
        return (c_size + 1u) * 1024u;
    }

    if (csd_structure == 0u) {
        uint32_t read_bl_len = csd[5] & 0x0Fu;
        uint32_t c_size = ((uint32_t)(csd[6] & 0x03u) << 10) |
                          ((uint32_t)csd[7] << 2) |
                          ((uint32_t)(csd[8] & 0xC0u) >> 6);
        uint32_t c_size_mult = ((uint32_t)(csd[9] & 0x03u) << 1) |
                               ((uint32_t)(csd[10] & 0x80u) >> 7);
        uint64_t block_len = 1ull << read_bl_len;
        uint64_t block_count = (uint64_t)(c_size + 1u) << (c_size_mult + 2u);
        return (uint32_t)((block_count * block_len) / MIA_SD_SECTOR_SIZE);
    }

    return 0;
}

static void sd_spi_init_once(void) {
    if (sd_spi_ready) {
        return;
    }

    // CS goes high before SCK becomes a clock, so the switch cannot clock a
    // stray bit into a selected card. The pads' default pull-down would
    // otherwise keep the card selected from reset until here.
    gpio_init(MIA_SD_CS_PIN);
    gpio_pull_up(MIA_SD_CS_PIN);
    gpio_put(MIA_SD_CS_PIN, true);
    gpio_set_dir(MIA_SD_CS_PIN, GPIO_OUT);

    spi_init(MIA_SD_SPI_PORT, MIA_SD_SPI_SLOW_BAUD);
    gpio_set_function(MIA_SD_MISO_PIN, GPIO_FUNC_SPI);
    gpio_set_function(MIA_SD_SCK_PIN, GPIO_FUNC_SPI);
    gpio_set_function(MIA_SD_MOSI_PIN, GPIO_FUNC_SPI);
    // The card leaves DO floating when it is not driving it; the SD spec asks
    // for a pull-up so that reads as 0xFF (idle), not as a response byte.
    gpio_pull_up(MIA_SD_MISO_PIN);

    sd_spi_ready = true;
}

void mia_sd_prepare_pins(void) {
    sd_spi_init_once();
}

// Drops every open file, the directory cursor and any load/save job. Used
// when the card is initialized or the filesystem is mounted again: FatFs
// objects from the old mount no longer work.
static void sd_forget_open_objects(void) {
    for (uint8_t i = 0; i < MIA_SD_MAX_HANDLES; i++) {
        sd_file_open[i] = false;
        sd_current_open_mode[i] = MIA_FS_OPEN_READ;
    }
    sd_dir_open = false;
    sd_eof = false;
    memset(&sd_job, 0, sizeof(sd_job));
}

static bool sd_init_failed(const char *step, uint8_t response) {
    sd_init_failure = step;
    sd_init_failure_response = response;
    return false;
}

// Puts the card in the idle state with CMD0. A card the MIA left behind on a
// reboot (`quit`, a flash, a crash) is still powered and may be in the middle
// of a command or still sending a data block, and then ignores or garbles the
// first CMD0. Before each retry, clock bytes with the card selected so a
// pending command completes and a pending block runs out, then try again.
static uint8_t sd_go_idle(void) {
    uint8_t response = 0xFFu;

    for (uint8_t attempt = 0; attempt < SD_CMD0_ATTEMPTS; attempt++) {
        sd_select();
        if (attempt > 0) {
            for (uint16_t i = 0; i < SD_FLUSH_BYTES; i++) {
                (void)sd_xfer(0xFFu);
            }
        }
        response = sd_command(SD_CMD0_GO_IDLE_STATE, 0, 0x95u);
        sd_deselect();
        if (response == 0x01u) {
            break;
        }
        sleep_ms(2);
    }

    return response;
}

static bool sd_card_init_once(void) {
    spi_set_baudrate(MIA_SD_SPI_PORT, MIA_SD_SPI_SLOW_BAUD);
    sd_deselect();
    for (uint8_t i = 0; i < 10u; i++) {
        (void)sd_xfer(0xFFu);
    }

    bool v2 = false;
    uint8_t response = sd_go_idle();
    if (response != 0x01u) {
        return sd_init_failed("CMD0", response);
    }

    sd_select();
    response = sd_command(SD_CMD8_SEND_IF_COND, 0x000001AAu, 0x87u);
    uint8_t r7[4] = {
        sd_xfer(0xFFu),
        sd_xfer(0xFFu),
        sd_xfer(0xFFu),
        sd_xfer(0xFFu),
    };
    sd_deselect();
    if (response == 0x01u && r7[2] == 0x01u && r7[3] == 0xAAu) {
        v2 = true;
    }

    absolute_time_t started = get_absolute_time();
    absolute_time_t deadline = delayed_by_ms(started, 2000);
    do {
        sd_select();
        response = sd_command(SD_CMD55_APP_CMD, 0, 0xFFu);
        sd_deselect();
        if (response > 0x01u) {
            continue;
        }

        sd_select();
        response = sd_command(SD_ACMD41_SD_SEND_OP_COND, v2 ? 0x40000000u : 0, 0xFFu);
        sd_deselect();
        if (response == 0) {
            break;
        }
        if (!sd_wait_idle(started)) {
            sleep_ms(1);
        }
    } while (!time_reached(deadline));

    if (response != 0) {
        return sd_init_failed("ACMD41", response);
    }

    uint8_t ocr[4] = {0};
    sd_select();
    response = sd_command(SD_CMD58_READ_OCR, 0, 0xFFu);
    if (response == 0) {
        for (uint8_t i = 0; i < 4u; i++) {
            ocr[i] = sd_xfer(0xFFu);
        }
    }
    sd_deselect();
    if (response != 0) {
        return sd_init_failed("CMD58", response);
    }

    bool high_capacity = v2 && ((ocr[0] & 0x40u) != 0);
    if (!high_capacity) {
        sd_select();
        response = sd_command(SD_CMD16_SET_BLOCKLEN, MIA_SD_SECTOR_SIZE, 0xFFu);
        sd_deselect();
        if (response != 0) {
            return sd_init_failed("CMD16", response);
        }
    }

    sd_initialized = true;
    sd_type = high_capacity ? MIA_SD_CARD_SDHC : (v2 ? MIA_SD_CARD_SD_V2 : MIA_SD_CARD_SD_V1);

    uint8_t csd[16];
    if (sd_read_csd(csd)) {
        sd_sectors = sd_decode_csd_sector_count(csd);
    }

    spi_set_baudrate(MIA_SD_SPI_PORT, MIA_SD_SPI_FAST_BAUD);
    sd_init_failure = NULL;
    return true;
}

bool mia_sd_card_init(void) {
    sd_spi_init_once();

    sd_initialized = false;
    sd_mounted = false;
    sd_forget_open_objects();
    sd_type = MIA_SD_CARD_NONE;
    sd_sectors = 0;
    mia_status_clear_flag(MIA_STAT_SD_PRESENT | MIA_STAT_FS_MOUNTED);

    bool ok = false;
    for (uint8_t attempt = 0; attempt < SD_INIT_ATTEMPTS && !ok; attempt++) {
        ok = sd_card_init_once();
    }

    if (ok) {
        mia_status_set_flag(MIA_STAT_SD_PRESENT);
    }
    sd_publish_state();
    return ok;
}

static uint32_t sd_lba_to_card_addr(uint32_t lba) {
    if (sd_type == MIA_SD_CARD_SDHC) {
        return lba;
    }

    return lba * MIA_SD_SECTOR_SIZE;
}

bool mia_sd_block_read(uint32_t lba, uint8_t *buffer) {
    if (!sd_initialized) {
        return false;
    }

    bool ok = false;
    sd_token_seen = 0xFFu;
    sd_select();
    uint8_t response = sd_command(SD_CMD17_READ_SINGLE_BLOCK, sd_lba_to_card_addr(lba), 0xFFu);
    if (response == 0) {
        ok = sd_read_token_data(buffer, MIA_SD_SECTOR_SIZE, 500);
    }
    sd_deselect();

    if (!ok) {
        sd_read_fail_count++;
        sd_read_fail_lba = lba;
        sd_read_fail_response = response;
        sd_read_fail_token = sd_token_seen;
    }
    return ok;
}

bool mia_sd_block_write(uint32_t lba, const uint8_t *buffer) {
    if (!sd_initialized) {
        return false;
    }

    bool ok = false;
    sd_select();
    uint8_t response = sd_command(SD_CMD24_WRITE_BLOCK, sd_lba_to_card_addr(lba), 0xFFu);
    if (response == 0 && sd_wait_ready(500)) {
        (void)sd_xfer(SD_DATA_TOKEN);
        spi_write_blocking(MIA_SD_SPI_PORT, buffer, MIA_SD_SECTOR_SIZE);
        (void)sd_xfer(0xFFu);
        (void)sd_xfer(0xFFu);

        uint8_t data_response = sd_xfer(0xFFu) & 0x1Fu;
        ok = (data_response == SD_WRITE_ACCEPTED) && sd_wait_ready(1000);
    }
    sd_deselect();

    return ok;
}

bool mia_sd_is_initialized(void) {
    return sd_initialized;
}

uint8_t mia_sd_card_type(void) {
    return sd_type;
}

uint32_t mia_sd_sector_count(void) {
    return sd_sectors;
}

static void sd_clear_buffers(void) {
    memset(&mem[MIA_SD_CONTROL_OFFSET], 0, MIA_SD_CONTROL_SIZE);
    memset(&mem[MIA_SD_SECTOR_OFFSET], 0, MIA_SD_SECTOR_SIZE);
    memset(&mem[MIA_FS_PATH_OFFSET], 0, MIA_FS_PATH_SIZE);
    memset(&mem[MIA_FS_DIR_ENTRY_OFFSET], 0, MIA_FS_DIR_ENTRY_SIZE);
    memset(&mem[MIA_FS_TRANSFER_OFFSET], 0, MIA_FS_TRANSFER_SIZE);
}

void mia_sd_init(void) {
    // Filled once, so status sys reports the deepest the stack has gone since boot.
    sysmon_stack_paint((uint32_t *)sd_wait_service_stack,
                       (uint32_t *)((char *)sd_wait_service_stack + sizeof(sd_wait_service_stack)));
    mia_sd_reset_runtime_state();
}

uint32_t mia_sd_wait_stack_size(void) {
    return sizeof(sd_wait_service_stack);
}

uint32_t mia_sd_wait_stack_peak(void) {
    return sysmon_stack_peak((const uint32_t *)sd_wait_service_stack,
                             (const uint32_t *)((const char *)sd_wait_service_stack + sizeof(sd_wait_service_stack)));
}

void mia_sd_reset_runtime_state(void) {
    sd_request_pending = false;
    sd_pending_request = sd_request_none;
    sd_dropped = false;
    if (sd_job.type != sd_job_none) {
        f_close(&sd_job.file);
    }
    memset(&sd_job, 0, sizeof(sd_job));
    sd_mounted = false;
    for (uint8_t i = 0; i < MIA_SD_MAX_HANDLES; i++) {
        if (sd_file_open[i]) {
            f_close(&sd_file[i]);
        }
        sd_file_open[i] = false;
        sd_current_open_mode[i] = MIA_FS_OPEN_READ;
        memset(&sd_file[i], 0, sizeof(sd_file[i]));
    }
    sd_dir_open = false;
    sd_eof = false;
    sd_last_error = 0;
    sd_last_fatfs_result = FR_OK;

    f_mount(NULL, "0:", 0);
    memset(&sd_fatfs, 0, sizeof(sd_fatfs));
    memset(&sd_dir, 0, sizeof(sd_dir));

    sd_clear_buffers();
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_VERSION] = MIA_SD_VERSION;
    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_REQUEST_LEN_L, MIA_FS_TRANSFER_SIZE);

    mia_status_clear_flag(MIA_STAT_SD_BUSY | MIA_STAT_FS_MOUNTED);
    if (sd_initialized) {
        mia_status_set_flag(MIA_STAT_SD_PRESENT);
    } else {
        mia_status_clear_flag(MIA_STAT_SD_PRESENT);
    }

    sd_configure_indexes();
    sd_publish_state();
}

static bool sd_request(uint8_t command, bool from_6502) {
    switch (command) {
        case MIA_CMD_SD_INIT:
        case MIA_CMD_SD_READ_SECTOR:
        case MIA_CMD_SD_WRITE_SECTOR:
        case MIA_CMD_SD_GET_INFO:
        case MIA_CMD_FS_MOUNT:
        case MIA_CMD_FS_OPENDIR:
        case MIA_CMD_FS_READDIR:
        case MIA_CMD_FS_OPEN:
        case MIA_CMD_FS_READ:
        case MIA_CMD_FS_CLOSE:
        case MIA_CMD_FS_LOAD_TO_MIA_RAM:
        case MIA_CMD_FS_WRITE:
        case MIA_CMD_FS_FILE_INFO:
        case MIA_CMD_FS_SYNC:
        case MIA_CMD_FS_SEEK:
        case MIA_CMD_FS_STAT:
        case MIA_CMD_FS_MKDIR:
        case MIA_CMD_FS_DELETE:
        case MIA_CMD_FS_RENAME:
        case MIA_CMD_FS_GET_FREE:
        case MIA_CMD_FS_SAVE_FROM_MIA_RAM:
        case MIA_CMD_FS_CHDIR:
        case MIA_CMD_FS_LOAD_PART:
            break;
        default:
            return false;
    }

    if (sd_request_pending || (mia_status_get() & MIA_STAT_SD_BUSY)) {
        error_push(ERROR_SD_BUSY);
        mia_irq_set_flag(IRQ_SD_ERROR);
        // The program that sent it waits for BUSY to clear and reads
        // LAST_ERROR, which the running command writes: sd_finish makes that
        // ERROR_SD_BUSY. The console's own commands only print the refusal.
        if (from_6502) {
            sd_dropped = true;
        }
        return false;
    }

    sd_dropped = false;
    sd_pending_request = command;
    __dmb();
    sd_request_pending = true;
    sd_set_busy(true);
    return true;
}

bool mia_sd_request(uint8_t command) {
    return sd_request(command, true);
}

bool mia_sd_console_request(uint8_t command) {
    return sd_request(command, false);
}

static void sd_set_last_error(uint8_t error, FRESULT fatfs_result) {
    sd_last_error = error;
    sd_last_fatfs_result = (uint8_t)fatfs_result;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_LAST_ERROR] = error;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FATFS_RESULT] = (uint8_t)fatfs_result;
}

static void sd_set_busy(bool busy) {
    if (busy) {
        mia_status_set_flag(MIA_STAT_SD_BUSY);
    } else {
        mia_status_clear_flag(MIA_STAT_SD_BUSY);
    }
    sd_publish_state();
}

static void sd_finish(bool ok, uint8_t error, FRESULT fatfs_result, bool fs_event) {
    if (!ok) {
        error_push(error);
    }
    // The result goes out before BUSY clears: the 6502 reads LAST_ERROR as
    // soon as it sees BUSY clear. If a 6502 command was dropped meanwhile, a
    // success becomes ERROR_SD_BUSY (queued when it was dropped). Commands
    // arrive in an interrupt on this core; held off here, none can be dropped
    // between the check and BUSY clearing.
    uint32_t irq = save_and_disable_interrupts();
    if (ok && sd_dropped) {
        ok = false;
        error = ERROR_SD_BUSY;
    }
    sd_set_last_error(ok ? 0 : error, fatfs_result);
    sd_set_busy(false);
    restore_interrupts(irq);
    mia_irq_set_flag(ok ? IRQ_SD_DONE : IRQ_SD_ERROR);

    if (fs_event) {
        mia_irq_set_flag(IRQ_FS_EVENT);
    }

    sd_publish_state();
}

static void sd_publish_state(void) {
    uint8_t status = 0;

    // FILE_HANDLE/EOF describe whichever slot SD_HANDLE_SELECT currently names.
    // EOF falls back to the transient sd_eof (set by FS_READDIR / the load-save
    // jobs, neither of which has "a slot") when the selected slot has no file
    // open - this is exactly today's single-handle behavior for anyone who
    // never touches SD_HANDLE_SELECT, since slot 0 is the reset-time default.
    uint8_t sel;
    bool sel_open = sd_require_valid_handle(&sel) && sd_file_open[sel];
    bool sel_eof = sel_open ? (f_eof(&sd_file[sel]) != 0) : sd_eof;

    if (sd_initialized) {
        status |= MIA_SD_STATUS_PRESENT | MIA_SD_STATUS_INITIALIZED;
    }
    if (sd_mounted) {
        status |= MIA_SD_STATUS_MOUNTED;
    }
    if (mia_status_get() & MIA_STAT_SD_BUSY) {
        status |= MIA_SD_STATUS_BUSY;
    }
    if (sel_open) {
        status |= MIA_SD_STATUS_FILE_OPEN;
    }
    if (sd_dir_open) {
        status |= MIA_SD_STATUS_DIR_OPEN;
    }
    if (sel_eof) {
        status |= MIA_SD_STATUS_EOF;
    }
    if (sd_last_error != 0) {
        status |= MIA_SD_STATUS_ERROR;
    }

    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_STATUS] = status;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_LAST_ERROR] = sd_last_error;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_CARD_TYPE] = sd_type;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_EOF] = sel_eof ? 1u : 0u;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_HANDLE] = sel_open ? 1u : 0u;
    mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FATFS_RESULT] = sd_last_fatfs_result;
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_CARD_SECTORS0, sd_sectors);

    if (sd_mounted) {
        mia_status_set_flag(MIA_STAT_FS_MOUNTED);
    } else {
        mia_status_clear_flag(MIA_STAT_FS_MOUNTED);
    }
}

static uint32_t sd_control_lba(void) {
    return sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_LBA0);
}

static uint16_t sd_control_request_len(void) {
    return sd_read_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_REQUEST_LEN_L);
}

// The whole 24-bit address: the jobs reject one past MIA RAM rather than
// wrapping it onto the video registers at $00000.
static uint32_t sd_control_dest_addr(void) {
    return sd_read_u24(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_DEST_ADDR_L);
}

static uint32_t sd_control_file_pos(void) {
    return sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0);
}

static uint32_t sd_control_transfer_len(void) {
    return sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_TRANSFER_LEN0);
}

static bool sd_open_mode_to_fatfs(uint8_t open_mode, BYTE *fatfs_mode) {
    switch (open_mode) {
        case MIA_FS_OPEN_READ:
            *fatfs_mode = FA_READ;
            return true;
        case MIA_FS_OPEN_WRITE_CREATE:
            *fatfs_mode = FA_WRITE | FA_CREATE_ALWAYS;
            return true;
        case MIA_FS_OPEN_WRITE_APPEND:
            *fatfs_mode = FA_WRITE | FA_OPEN_APPEND;
            return true;
        case MIA_FS_OPEN_READ_WRITE:
            *fatfs_mode = FA_READ | FA_WRITE | FA_OPEN_ALWAYS;
            return true;
        default:
            return false;
    }
}

static void sd_prepare_fatfs_path_from(uint32_t offset, uint32_t size, char out[MIA_FS_PATH_SIZE + 3u]) {
    const char *in = (const char *)&mem[offset];
    uint32_t out_i = 0;

    out[out_i++] = '0';
    out[out_i++] = ':';
    // An empty path buffer is left as bare "0:" (FatFs's own notation for "the
    // current directory of drive 0", available since FF_FS_RPATH enables
    // per-volume CWD tracking - see sd_request_chdir) rather than forced to
    // "0:/" (root). This is what makes FS_CHDIR affect every other command
    // for free: nothing here needs to know or prepend the current directory
    // itself, FatFs already resolves it. Before FS_CHDIR existed the CWD was
    // always root anyway, so this is not a behavior change for anyone who
    // never calls CHDIR.

    for (uint32_t i = 0; i < size - 1u && in[i] != '\0' && out_i < MIA_FS_PATH_SIZE + 2u; i++) {
        out[out_i++] = in[i] == '\\' ? '/' : in[i];
    }
    out[out_i] = '\0';
}

static void sd_prepare_fatfs_path(char out[MIA_FS_PATH_SIZE + 3u]) {
    sd_prepare_fatfs_path_from(MIA_FS_PATH_OFFSET, MIA_FS_PATH_SIZE, out);
}

static void sd_prepare_fatfs_path2(char out[MIA_FS_PATH_SIZE + 3u]) {
    sd_prepare_fatfs_path_from(MIA_FS_PATH2_OFFSET, MIA_FS_PATH2_SIZE, out);
}

static void sd_clear_dir_entry(void) {
    memset(&mem[MIA_FS_DIR_ENTRY_OFFSET], 0, MIA_FS_DIR_ENTRY_SIZE);
}

static void sd_fill_dir_entry(const FILINFO *info) {
    sd_clear_dir_entry();

    const char *name = info->fname;
    uint32_t name_len = 0;
    while (name[name_len] != '\0' && name_len < MIA_FS_DIR_ENTRY_SIZE - MIA_FS_DIR_NAME - 1u) {
        mem[MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_NAME + name_len] = (uint8_t)name[name_len];
        name_len++;
    }

    mem[MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_ATTR] = info->fattrib;
    mem[MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_NAME_LEN] = (uint8_t)name_len;
    sd_write_u32(MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_SIZE0, (uint32_t)info->fsize);
    sd_write_u16(MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_DATE_L, info->fdate);
    sd_write_u16(MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_TIME_L, info->ftime);
}

// Publishes SD_FILE_SIZE/SD_FILE_POS for the given slot (pass anything >=
// MIA_SD_MAX_HANDLES, or a closed slot, to publish the "no file" zeros).
static void sd_update_file_position(uint8_t slot) {
    if (slot >= MIA_SD_MAX_HANDLES || !sd_file_open[slot]) {
        sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, 0);
        sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, 0);
        return;
    }

    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, (uint32_t)f_size(&sd_file[slot]));
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, (uint32_t)f_tell(&sd_file[slot]));
}

static bool sd_mount_filesystem(FRESULT *out_result) {
    // A new mount invalidates the old one's files and directory cursor.
    // (Before disk_initialize skipped a card that still answers, the card
    // initialization dropped them.)
    sd_mounted = false;
    sd_forget_open_objects();
    FRESULT fr = f_mount(&sd_fatfs, "0:", 1);
    sd_mount_first_result = (uint8_t)fr;
    // A first mount after a reboot or a 6502 reset has been seen to fail while
    // the next one works. Try once more, initializing the card from scratch,
    // when the failure could be the card rather than the filesystem on it.
    if (fr == FR_DISK_ERR || fr == FR_NOT_READY || fr == FR_NO_FILESYSTEM) {
        sd_mount_retry_count++;
        sd_initialized = false;
        fr = f_mount(&sd_fatfs, "0:", 1);
    }
    sd_mount_last_result = (uint8_t)fr;
    if (fr == FR_OK) {
        sd_mount_ok_count++;
    } else {
        sd_mount_fail_count++;
    }
    *out_result = fr;
    sd_mounted = (fr == FR_OK);
    return sd_mounted;
}

// Asks the card for its status. A card that was pulled does not answer, and
// neither does a newly inserted one, because it has not been initialized yet.
static bool sd_card_answers(void) {
    sd_select();
    uint8_t response = sd_command(SD_CMD13_SEND_STATUS, 0, 0xFFu);
    (void)sd_xfer(0xFFu); // second byte of the status response
    sd_deselect();
    return (response & 0x80u) == 0;
}

bool mia_sd_card_still_ready(void) {
    return sd_initialized && (sd_card_answers() || sd_card_answers());
}

// MIA has no card-detect pin, so before each filesystem command it checks that
// the mounted card still answers, asking twice so one bad transfer does not
// count. If it does not, the card was pulled or swapped: remount, as FS_MOUNT
// does, so the command runs on the card now in the socket. That drops every
// open file and the directory cursor, and the current directory goes back to
// the root. With no card, the remount fails and the command reports it.
static void sd_remount_if_card_changed(void) {
    if (!sd_mounted || sd_card_answers() || sd_card_answers()) {
        return;
    }

    FRESULT fr;
    (void)sd_mount_filesystem(&fr);
}

static bool sd_require_mounted(FRESULT *out_result) {
    if (sd_mounted) {
        *out_result = FR_OK;
        return true;
    }

    return sd_mount_filesystem(out_result);
}

mia_sd_boot_file_result_t mia_sd_read_boot_file(const char *path, uint8_t *buffer,
                                                size_t size, size_t *out_length) {
    // Static so the 512-byte sector buffer inside FIL stays off the boot stack.
    static FIL file;
    mia_sd_boot_file_result_t result = MIA_SD_BOOT_FILE_OK;
    FRESULT fr;

    *out_length = 0;
    if (!sd_mount_filesystem(&fr)) {
        result = MIA_SD_BOOT_FILE_NO_CARD;
    } else {
        fr = f_open(&file, path, FA_READ);
        if (fr == FR_NO_FILE || fr == FR_NO_PATH) {
            result = MIA_SD_BOOT_FILE_MISSING;
        } else if (fr != FR_OK) {
            result = MIA_SD_BOOT_FILE_READ_ERROR;
        } else {
            if (f_size(&file) > size) {
                result = MIA_SD_BOOT_FILE_TOO_LARGE;
            } else {
                UINT read = 0;
                fr = f_read(&file, buffer, (UINT)f_size(&file), &read);
                if (fr != FR_OK || read != f_size(&file)) {
                    result = MIA_SD_BOOT_FILE_READ_ERROR;
                } else {
                    *out_length = read;
                }
            }
            f_close(&file);
        }
    }

    f_mount(NULL, "0:", 0);
    memset(&sd_fatfs, 0, sizeof(sd_fatfs));
    memset(&file, 0, sizeof(file));
    sd_mounted = false;
    sd_publish_state();
    return result;
}

static void sd_job_update_progress(void) {
    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, (uint16_t)sd_job.total);
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, sd_job.total);
}

static void sd_finish_job(bool ok, uint8_t error, FRESULT fr) {
    sd_job_type_t type = sd_job.type;

    if (ok && (type == sd_job_load || type == sd_job_load_part)) {
        sd_eof = f_eof(&sd_job.file) != 0;
    }
    if (ok && type == sd_job_save) {
        sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, (uint32_t)f_size(&sd_job.file));
    }

    FRESULT close_fr = f_close(&sd_job.file);
    if (ok && close_fr != FR_OK) {
        ok = false;
        error = ERROR_FS_CLOSE_FAILED;
        fr = close_fr;
    }

    memset(&sd_job, 0, sizeof(sd_job));
    sd_finish(ok, error, fr, true);
}

static bool sd_start_load_job(uint32_t dest, uint32_t max_len, uint8_t *out_error, FRESULT *out_result) {
    if (dest >= MIA_RAM_SIZE) {
        *out_result = FR_INVALID_PARAMETER;
        *out_error = ERROR_FS_INVALID_REQUEST;
        return false;
    }

    char path[MIA_FS_PATH_SIZE + 3u];
    sd_prepare_fatfs_path(path);

    memset(&sd_job, 0, sizeof(sd_job));
    FRESULT fr = f_open(&sd_job.file, path, FA_READ);
    if (fr != FR_OK) {
        *out_result = fr;
        *out_error = ERROR_FS_OPEN_FAILED;
        return false;
    }

    sd_job.type = sd_job_load;
    sd_job.addr = dest;
    sd_job.limit = max_len;
    sd_job.total = 0;
    sd_eof = false;

    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, 0);
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, (uint32_t)f_size(&sd_job.file));
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, 0);
    *out_result = FR_OK;
    *out_error = 0;
    return true;
}

// FS_LOAD_PART: loads rows of row_len bytes. Row r starts at file offset
// offset + r * file_stride and lands at MIA RAM dest + r * ram_stride; rows 0
// means one contiguous run. Reaching EOF ends the load early, as
// FS_LOAD_TO_MIA_RAM does; SD_FILE_POS then says how many bytes arrived.
static bool sd_start_part_job(uint32_t dest, uint32_t row_len, uint32_t offset, uint32_t rows,
                              uint32_t file_stride, uint32_t ram_stride,
                              uint8_t *out_error, FRESULT *out_result) {
    if (rows == 0) {
        rows = 1;
    }
    uint64_t end = (uint64_t)dest + (uint64_t)(rows - 1u) * ram_stride + row_len;
    if (row_len == 0 || end > MIA_RAM_SIZE) {
        *out_result = FR_INVALID_PARAMETER;
        *out_error = ERROR_FS_INVALID_REQUEST;
        return false;
    }

    char path[MIA_FS_PATH_SIZE + 3u];
    sd_prepare_fatfs_path(path);

    memset(&sd_job, 0, sizeof(sd_job));
    FRESULT fr = f_open(&sd_job.file, path, FA_READ);
    if (fr == FR_OK) {
        fr = f_lseek(&sd_job.file, offset);
        if (fr != FR_OK) {
            f_close(&sd_job.file);
            memset(&sd_job, 0, sizeof(sd_job));
            *out_result = fr;
            *out_error = ERROR_FS_SEEK_FAILED;
            return false;
        }
    } else {
        *out_result = fr;
        *out_error = ERROR_FS_OPEN_FAILED;
        return false;
    }

    sd_job.type = sd_job_load_part;
    sd_job.addr = dest;
    sd_job.limit = row_len;
    sd_job.rows_left = rows;
    sd_job.file_pos = offset;
    sd_job.file_stride = file_stride;
    sd_job.ram_stride = ram_stride;
    sd_eof = false;

    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, 0);
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, (uint32_t)f_size(&sd_job.file));
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, 0);
    *out_result = FR_OK;
    *out_error = 0;
    return true;
}

static bool sd_start_save_job(uint32_t source, uint32_t length, uint8_t *out_error, FRESULT *out_result) {
    if (source > MIA_RAM_SIZE || length > MIA_RAM_SIZE - source) {
        *out_result = FR_INVALID_PARAMETER;
        *out_error = ERROR_FS_INVALID_REQUEST;
        return false;
    }

    uint8_t open_mode = mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_OPEN_MODE];
    BYTE fatfs_mode = 0;
    if (!sd_open_mode_to_fatfs(open_mode, &fatfs_mode) || (fatfs_mode & FA_WRITE) == 0) {
        *out_result = FR_DENIED;
        *out_error = ERROR_FS_INVALID_REQUEST;
        return false;
    }

    char path[MIA_FS_PATH_SIZE + 3u];
    sd_prepare_fatfs_path(path);

    memset(&sd_job, 0, sizeof(sd_job));
    FRESULT fr = f_open(&sd_job.file, path, fatfs_mode);
    if (fr != FR_OK) {
        *out_result = fr;
        *out_error = ERROR_FS_OPEN_FAILED;
        return false;
    }

    sd_job.type = sd_job_save;
    sd_job.addr = source;
    sd_job.limit = length;
    sd_job.total = 0;
    sd_eof = false;

    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, 0);
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0, (uint32_t)f_size(&sd_job.file));
    sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0, 0);
    *out_result = FR_OK;
    *out_error = 0;
    return true;
}

static void sd_job_step_load(void) {
    if (sd_job.addr >= MIA_RAM_SIZE || (sd_job.limit != 0 && sd_job.total >= sd_job.limit)) {
        sd_finish_job(true, 0, FR_OK);
        return;
    }

    uint32_t remaining_ram = MIA_RAM_SIZE - sd_job.addr;
    uint32_t remaining_limit = sd_job.limit == 0 ? remaining_ram : sd_job.limit - sd_job.total;
    uint32_t chunk = SD_JOB_CHUNK_SIZE;

    if (remaining_ram == 0 || remaining_limit == 0) {
        sd_finish_job(true, 0, FR_OK);
        return;
    }
    if (chunk > remaining_ram) {
        chunk = remaining_ram;
    }
    if (chunk > remaining_limit) {
        chunk = remaining_limit;
    }

    UINT br = 0;
    FRESULT fr = f_read(&sd_job.file, sd_job_buffer, chunk, &br);
    if (fr != FR_OK) {
        sd_finish_job(false, ERROR_FS_READ_FAILED, fr);
        return;
    }

    for (UINT i = 0; i < br; i++) {
        uint32_t offset = sd_job.addr + i;
        mem[offset] = sd_job_buffer[i];
    }
    mia_video_mark_dirty_range(sd_job.addr, br);
    mia_audio_ram_changed(sd_job.addr, br);

    sd_job.addr += br;
    sd_job.total += br;
    sd_job_update_progress();

    if (br == 0 || br < chunk || f_eof(&sd_job.file) != 0 ||
        (sd_job.limit != 0 && sd_job.total >= sd_job.limit)) {
        sd_finish_job(true, 0, FR_OK);
    }
}

static void sd_job_step_load_part(void) {
    uint32_t chunk = sd_job.limit - sd_job.row_done;
    if (chunk > SD_JOB_CHUNK_SIZE) {
        chunk = SD_JOB_CHUNK_SIZE;
    }

    UINT br = 0;
    FRESULT fr = f_read(&sd_job.file, sd_job_buffer, chunk, &br);
    if (fr != FR_OK) {
        sd_finish_job(false, ERROR_FS_READ_FAILED, fr);
        return;
    }

    uint32_t at = sd_job.addr + sd_job.row_done;
    memcpy(&mem[at], sd_job_buffer, br);
    mia_video_mark_dirty_range(at, br);
    mia_audio_ram_changed(at, br);
    sd_job.row_done += br;
    sd_job.total += br;
    sd_job_update_progress();

    if (br < chunk) {
        sd_finish_job(true, 0, FR_OK);
        return;
    }
    if (sd_job.row_done < sd_job.limit) {
        return;
    }

    if (--sd_job.rows_left == 0) {
        sd_finish_job(true, 0, FR_OK);
        return;
    }
    sd_job.addr += sd_job.ram_stride;
    sd_job.row_done = 0;
    sd_job.file_pos += sd_job.file_stride;
    fr = f_lseek(&sd_job.file, sd_job.file_pos);
    if (fr != FR_OK) {
        sd_finish_job(false, ERROR_FS_SEEK_FAILED, fr);
    }
}

static void sd_job_step_save(void) {
    if (sd_job.total >= sd_job.limit) {
        sd_finish_job(true, 0, FR_OK);
        return;
    }

    uint32_t remaining = sd_job.limit - sd_job.total;
    uint32_t chunk = remaining > SD_JOB_CHUNK_SIZE ? SD_JOB_CHUNK_SIZE : remaining;
    memcpy(sd_job_buffer, &mem[sd_job.addr], chunk);

    UINT bw = 0;
    FRESULT fr = f_write(&sd_job.file, sd_job_buffer, chunk, &bw);
    if (bw != 0) {
        sd_job.addr += bw;
        sd_job.total += bw;
        sd_job_update_progress();
    }

    if (fr != FR_OK || bw != chunk) {
        sd_finish_job(false, ERROR_FS_WRITE_FAILED, fr);
        return;
    }

    if (sd_job.total >= sd_job.limit) {
        sd_finish_job(true, 0, FR_OK);
    }
}

static void sd_service_job(void) {
    uint32_t start = time_us_32();

    do {
        if (sd_job.type == sd_job_load) {
            sd_job_step_load();
        } else if (sd_job.type == sd_job_load_part) {
            sd_job_step_load_part();
        } else if (sd_job.type == sd_job_save) {
            sd_job_step_save();
        } else {
            return;
        }
    } while (sd_job.type != sd_job_none &&
             (uint32_t)(time_us_32() - start) < MIA_SD_SERVICE_BUDGET_US);

    sd_publish_state();
}

void mia_sd_set_wait_service(void (*service)(void)) {
    sd_wait_service = service;
}

void mia_sd_service(void) {
    sd_wait_service_allowed = true;
    sd_service_request();
    sd_wait_service_allowed = false;
}

static void sd_service_request(void) {
    if (sd_job.type != sd_job_none) {
        sd_service_job();
        return;
    }

    if (!sd_request_pending) {
        return;
    }

    uint8_t command = sd_pending_request;
    sd_pending_request = sd_request_none;
    sd_request_pending = false;

    bool ok = true;
    uint8_t error = 0;
    FRESULT fr = FR_OK;
    bool fs_event = command >= MIA_CMD_FS_MOUNT;
    bool deferred = false;

    sd_eof = false;
    sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, 0);

    if (fs_event && command != MIA_CMD_FS_MOUNT) {
        sd_remount_if_card_changed();
    }

    switch ((sd_request_t)command) {
        case sd_request_init:
            ok = mia_sd_card_init();
            error = ERROR_SD_INIT_FAILED;
            break;

        case sd_request_read_sector:
            ok = mia_sd_block_read(sd_control_lba(), &mem[MIA_SD_SECTOR_OFFSET]);
            error = sd_initialized ? ERROR_SD_READ_FAILED : ERROR_SD_NOT_READY;
            if (ok) {
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, MIA_SD_SECTOR_SIZE);
            }
            break;

        case sd_request_write_sector:
            ok = mia_sd_block_write(sd_control_lba(), &mem[MIA_SD_SECTOR_OFFSET]);
            error = sd_initialized ? ERROR_SD_WRITE_FAILED : ERROR_SD_NOT_READY;
            if (ok) {
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, MIA_SD_SECTOR_SIZE);
            }
            break;

        case sd_request_get_info:
            ok = sd_initialized;
            error = ERROR_SD_NOT_READY;
            break;

        case sd_request_mount:
            ok = sd_mount_filesystem(&fr);
            error = ERROR_FS_MOUNT_FAILED;
            break;

        case sd_request_opendir: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            if (sd_dir_open) {
                f_closedir(&sd_dir);
                sd_dir_open = false;
            }
            char path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(path);
            fr = f_opendir(&sd_dir, path);
            ok = (fr == FR_OK);
            sd_dir_open = ok;
            error = ERROR_FS_DIR_FAILED;
            sd_clear_dir_entry();
            break;
        }

        case sd_request_readdir: {
            if (!sd_dir_open) {
                ok = false;
                error = ERROR_FS_DIR_FAILED;
                fr = FR_INVALID_OBJECT;
                break;
            }
            FILINFO info;
            fr = f_readdir(&sd_dir, &info);
            ok = (fr == FR_OK);
            error = ERROR_FS_DIR_FAILED;
            if (ok) {
                if (info.fname[0] == '\0') {
                    sd_eof = true;
                    sd_clear_dir_entry();
                } else {
                    sd_fill_dir_entry(&info);
                }
            }
            break;
        }

        case sd_request_open: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            uint8_t open_mode = mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_OPEN_MODE];
            BYTE fatfs_mode = 0;
            if (!sd_open_mode_to_fatfs(open_mode, &fatfs_mode)) {
                ok = false;
                error = ERROR_FS_INVALID_REQUEST;
                fr = FR_DENIED;
                break;
            }
            // Multi-handle FS_OPEN requires an explicit FS_CLOSE first, unlike the
            // old single-handle behavior that silently replaced whatever was open -
            // an unexpected re-open of a slot is much more likely a program bug
            // than an intentional replace.
            if (sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_HANDLE_ALREADY_OPEN;
                fr = FR_DENIED;
                break;
            }
            char path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(path);
            fr = f_open(&sd_file[slot], path, fatfs_mode);
            ok = (fr == FR_OK);
            sd_file_open[slot] = ok;
            sd_current_open_mode[slot] = ok ? open_mode : MIA_FS_OPEN_READ;
            error = ERROR_FS_OPEN_FAILED;
            sd_update_file_position(slot);
            break;
        }

        case sd_request_read: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_NO_FILE_OPEN;
                fr = FR_INVALID_OBJECT;
                break;
            }
            uint16_t requested = sd_control_request_len();
            if (requested == 0 || requested > MIA_FS_TRANSFER_SIZE) {
                requested = MIA_FS_TRANSFER_SIZE;
            }
            UINT br = 0;
            fr = f_read(&sd_file[slot], &mem[MIA_FS_TRANSFER_OFFSET], requested, &br);
            ok = (fr == FR_OK);
            error = ERROR_FS_READ_FAILED;
            if (ok) {
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, (uint16_t)br);
            }
            sd_update_file_position(slot);
            break;
        }

        case sd_request_write: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_NO_FILE_OPEN;
                fr = FR_INVALID_OBJECT;
                break;
            }
            uint16_t requested = sd_control_request_len();
            if (requested == 0 || requested > MIA_FS_TRANSFER_SIZE) {
                requested = MIA_FS_TRANSFER_SIZE;
            }
            UINT bw = 0;
            fr = f_write(&sd_file[slot], &mem[MIA_FS_TRANSFER_OFFSET], requested, &bw);
            ok = (fr == FR_OK) && (bw == requested);
            error = ERROR_FS_WRITE_FAILED;
            sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, (uint16_t)bw);
            sd_update_file_position(slot);
            break;
        }

        case sd_request_file_info: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_NO_FILE_OPEN;
                fr = FR_INVALID_OBJECT;
                break;
            }
            sd_update_file_position(slot);
            fr = FR_OK;
            ok = true;
            break;
        }

        case sd_request_sync: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_NO_FILE_OPEN;
                fr = FR_INVALID_OBJECT;
                break;
            }
            fr = f_sync(&sd_file[slot]);
            ok = (fr == FR_OK);
            error = ERROR_FS_SYNC_FAILED;
            sd_update_file_position(slot);
            break;
        }

        case sd_request_seek: {
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (!sd_file_open[slot]) {
                ok = false;
                error = ERROR_FS_NO_FILE_OPEN;
                fr = FR_INVALID_OBJECT;
                break;
            }
            fr = f_lseek(&sd_file[slot], sd_control_file_pos());
            ok = (fr == FR_OK);
            error = ERROR_FS_SEEK_FAILED;
            sd_update_file_position(slot);
            break;
        }

        case sd_request_stat: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            char path[MIA_FS_PATH_SIZE + 3u];
            FILINFO info;
            sd_prepare_fatfs_path(path);
            fr = f_stat(path, &info);
            ok = (fr == FR_OK);
            error = ERROR_FS_STAT_FAILED;
            if (ok) {
                sd_fill_dir_entry(&info);
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, MIA_FS_DIR_ENTRY_SIZE);
            }
            break;
        }

        case sd_request_mkdir: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            char path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(path);
            fr = f_mkdir(path);
            ok = (fr == FR_OK);
            error = ERROR_FS_MKDIR_FAILED;
            break;
        }

        case sd_request_chdir: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            // f_chdir persists across requests as part of the mounted FATFS
            // work area (FF_FS_RPATH >= 1 in ffconf.h) - it is not reset until
            // the next f_mount (see sd_mount_filesystem/sd_require_mounted),
            // so this needs no dedicated "current directory" state of its
            // own here. Every other path-taking command already resolves a
            // relative path against it for free, once sd_prepare_fatfs_path
            // stops forcing an empty path to root (see that function).
            char path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(path);
            fr = f_chdir(path);
            ok = (fr == FR_OK);
            error = ERROR_FS_DIR_FAILED;
            break;
        }

        case sd_request_delete: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            char path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(path);
            fr = f_unlink(path);
            ok = (fr == FR_OK);
            error = ERROR_FS_DELETE_FAILED;
            break;
        }

        case sd_request_rename: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            char old_path[MIA_FS_PATH_SIZE + 3u];
            char new_path[MIA_FS_PATH_SIZE + 3u];
            sd_prepare_fatfs_path(old_path);
            sd_prepare_fatfs_path2(new_path);
            fr = f_rename(old_path, new_path);
            ok = (fr == FR_OK);
            error = ERROR_FS_RENAME_FAILED;
            break;
        }

        case sd_request_get_free: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            FATFS *fs = NULL;
            DWORD free_clusters = 0;
            fr = f_getfree("0:", &free_clusters, &fs);
            ok = (fr == FR_OK && fs != NULL);
            error = ERROR_FS_FREE_FAILED;
            if (ok) {
                uint32_t total_clusters = fs->n_fatent > 2u ? (uint32_t)(fs->n_fatent - 2u) : 0u;
                uint16_t cluster_sectors = fs->csize;
                sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FREE_CLUSTERS0, (uint32_t)free_clusters);
                sd_write_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_TOTAL_CLUSTERS0, total_clusters);
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_CLUSTER_SECTORS_L, cluster_sectors);
                sd_write_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L, 10u);
            }
            break;
        }

        case sd_request_close: {
            // FS_CLOSE now closes only the selected file-handle slot. It used to
            // also close the (then-singular, now-shared) directory cursor as a
            // side effect - dropped, since with multiple handles that coupling
            // would let closing an unrelated file silently kill an in-progress
            // FS_OPENDIR/FS_READDIR listing. The directory cursor is closed by a
            // fresh FS_OPENDIR or by mia_sd_reset_runtime_state, same as before.
            uint8_t slot;
            if (!sd_require_valid_handle(&slot)) {
                ok = false;
                error = ERROR_FS_INVALID_HANDLE;
                fr = FR_INVALID_PARAMETER;
                break;
            }
            if (sd_file_open[slot]) {
                fr = f_close(&sd_file[slot]);
                ok = (fr == FR_OK);
                error = ERROR_FS_CLOSE_FAILED;
            }
            sd_file_open[slot] = false;
            sd_current_open_mode[slot] = MIA_FS_OPEN_READ;
            sd_update_file_position(slot);
            break;
        }

        case sd_request_load: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            uint32_t max_len = sd_control_request_len();
            ok = sd_start_load_job(sd_control_dest_addr(), max_len, &error, &fr);
            deferred = ok;
            break;
        }

        case sd_request_load_part: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            uint32_t control = MIA_SD_CONTROL_OFFSET;
            ok = sd_start_part_job(sd_control_dest_addr(),
                                   sd_control_transfer_len(),
                                   sd_read_u32(control + MIA_SD_CONTROL_PART_OFFSET0),
                                   sd_read_u16(control + MIA_SD_CONTROL_PART_ROWS_L),
                                   sd_read_u32(control + MIA_SD_CONTROL_PART_FILE_STRIDE0),
                                   sd_read_u24(control + MIA_SD_CONTROL_PART_RAM_STRIDE_L),
                                   &error, &fr);
            deferred = ok;
            break;
        }

        case sd_request_save: {
            if (!sd_require_mounted(&fr)) {
                ok = false;
                error = ERROR_FS_MOUNT_FAILED;
                break;
            }
            ok = sd_start_save_job(sd_control_dest_addr(), sd_control_transfer_len(), &error, &fr);
            deferred = ok;
            break;
        }

        case sd_request_none:
        default:
            ok = false;
            error = ERROR_FS_INVALID_REQUEST;
            fr = FR_INVALID_PARAMETER;
            break;
    }

    if (!deferred) {
        sd_finish(ok, error, fr, fs_event);
    }
}

// ---- Console file output (see sd.h) -------------------------------------

static FIL sd_console_file;
static bool sd_console_file_open;
static bool sd_console_mounted_here;

static void sd_console_unmount_if_ours(void) {
    if (!sd_console_mounted_here) {
        return;
    }
    f_mount(NULL, "0:", 0);
    memset(&sd_fatfs, 0, sizeof(sd_fatfs));
    sd_mounted = false;
    sd_console_mounted_here = false;
    sd_publish_state();
}

const char *mia_sd_console_open(const char *path) {
    if (sd_console_file_open) {
        return "a console file is already open";
    }
    if (sd_request_pending || sd_job.type != sd_job_none ||
        (mia_status_get() & MIA_STAT_SD_BUSY)) {
        return "SD busy with a 6502 request; try again";
    }

    char fatfs_path[MIA_FS_PATH_SIZE + 3u];
    uint32_t out_i = 0;
    fatfs_path[out_i++] = '0';
    fatfs_path[out_i++] = ':';
    for (uint32_t i = 0; path[i] != '\0' && out_i < sizeof(fatfs_path) - 1u; i++) {
        fatfs_path[out_i++] = path[i] == '\\' ? '/' : path[i];
    }
    fatfs_path[out_i] = '\0';

    if (!sd_mounted) {
        FRESULT mount_fr;
        if (!sd_mount_filesystem(&mount_fr)) {
            sd_publish_state();
            return "no card, or the card does not mount";
        }
        sd_console_mounted_here = true;
        sd_publish_state();
    }

    sd_wait_service_allowed = true;
    FRESULT fr = f_open(&sd_console_file, fatfs_path, FA_WRITE | FA_CREATE_ALWAYS);
    sd_wait_service_allowed = false;
    if (fr != FR_OK) {
        sd_console_unmount_if_ours();
        return "cannot create the file";
    }

    sd_console_file_open = true;
    return NULL;
}

const char *mia_sd_console_write(const void *data, uint32_t length) {
    if (!sd_console_file_open) {
        return "no console file open";
    }

    UINT written = 0;
    sd_wait_service_allowed = true;
    FRESULT fr = f_write(&sd_console_file, data, (UINT)length, &written);
    sd_wait_service_allowed = false;
    if (fr != FR_OK || written != length) {
        return "write failed (card full?)";
    }
    return NULL;
}

const char *mia_sd_console_close(void) {
    if (!sd_console_file_open) {
        return NULL;
    }

    sd_wait_service_allowed = true;
    FRESULT fr = f_close(&sd_console_file);
    sd_wait_service_allowed = false;
    memset(&sd_console_file, 0, sizeof(sd_console_file));
    sd_console_file_open = false;
    sd_console_unmount_if_ours();
    return fr == FR_OK ? NULL : "close failed";
}

void mia_sd_print_summary(void) {
    const char *card = "none";
    if (sd_type == MIA_SD_CARD_SD_V1) {
        card = "SD v1";
    } else if (sd_type == MIA_SD_CARD_SD_V2) {
        card = "SD v2";
    } else if (sd_type == MIA_SD_CARD_SDHC) {
        card = "SDHC/SDXC";
    }

    printf("  SD:     %s  card:%s  fs:%s\n",
           sd_initialized ? "ready" : "not ready",
           card,
           sd_mounted ? "mounted" : "unmounted");
}

void mia_sd_print_status(void) {
    uint8_t sel;
    bool sel_valid = sd_require_valid_handle(&sel);
    bool sel_open = sel_valid && sd_file_open[sel];
    bool sel_eof = sel_open ? (f_eof(&sd_file[sel]) != 0) : sd_eof;
    uint8_t open_count = 0;
    for (uint8_t i = 0; i < MIA_SD_MAX_HANDLES; i++) {
        if (sd_file_open[i]) {
            open_count++;
        }
    }

    printf("SD/FS:\n");
    printf("  state:     initialized:%s mounted:%s busy:%s dir:%s job:%u\n",
           sd_initialized ? "yes" : "no",
           sd_mounted ? "yes" : "no",
           (mia_status_get() & MIA_STAT_SD_BUSY) ? "yes" : "no",
           sd_dir_open ? "open" : "closed",
           (unsigned)sd_job.type);
    printf("  handles:   max:%u open:%u selected:%u (%s) selected-file:%s eof:%s\n",
           (unsigned)MIA_SD_MAX_HANDLES,
           (unsigned)open_count,
           (unsigned)sel,
           sel_valid ? "valid" : "invalid",
           sel_open ? "open" : "closed",
           sel_eof ? "yes" : "no");
    printf("  card:      type:%u sectors:%lu capacity:%lu MiB\n",
           (unsigned)sd_type,
           (unsigned long)sd_sectors,
           (unsigned long)(sd_sectors / 2048u));
    if (sd_init_failure != NULL) {
        printf("  init:      failed at %s (card answered 0x%02X)\n",
               sd_init_failure, (unsigned)sd_init_failure_response);
    }
    printf("  mounts:    ok:%lu failed:%lu retried:%lu last: first-try fatfs:%u final fatfs:%u\n",
           (unsigned long)sd_mount_ok_count,
           (unsigned long)sd_mount_fail_count,
           (unsigned long)sd_mount_retry_count,
           (unsigned)sd_mount_first_result,
           (unsigned)sd_mount_last_result);
    if (sd_read_fail_count != 0) {
        printf("  reads:     failed:%lu last lba:%lu cmd17:0x%02X token:0x%02X\n",
               (unsigned long)sd_read_fail_count,
               (unsigned long)sd_read_fail_lba,
               (unsigned)sd_read_fail_response,
               (unsigned)sd_read_fail_token);
    }
    printf("  pins:      SPI%u MISO:%u CS:%u SCK:%u MOSI:%u fast:%u Hz\n",
           (unsigned)MIA_SD_SPI_INSTANCE,
           (unsigned)MIA_SD_MISO_PIN,
           (unsigned)MIA_SD_CS_PIN,
           (unsigned)MIA_SD_SCK_PIN,
           (unsigned)MIA_SD_MOSI_PIN,
           (unsigned)MIA_SD_SPI_FAST_BAUD);
    printf("  block:     control:$%05X-$%05X sector:$%05X-$%05X path:$%05X-$%05X\n",
           MIA_SD_CONTROL_OFFSET,
           MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_SIZE - 1u,
           MIA_SD_SECTOR_OFFSET,
           MIA_SD_SECTOR_OFFSET + MIA_SD_SECTOR_SIZE - 1u,
           MIA_FS_PATH_OFFSET,
           MIA_FS_PATH_OFFSET + MIA_FS_PATH_SIZE - 1u);
    printf("             dir:$%05X-$%05X transfer:$%05X-$%05X\n",
           MIA_FS_DIR_ENTRY_OFFSET,
           MIA_FS_DIR_ENTRY_OFFSET + MIA_FS_DIR_ENTRY_SIZE - 1u,
           MIA_FS_TRANSFER_OFFSET,
           MIA_FS_TRANSFER_OFFSET + MIA_FS_TRANSFER_SIZE - 1u);
    printf("  indexes:   control:$%02X sector:$%02X path:$%02X dir:$%02X transfer:$%02X path2:$%02X\n",
           MIA_SD_INDEX_CONTROL,
           MIA_SD_INDEX_SECTOR,
           MIA_FS_INDEX_PATH,
           MIA_FS_INDEX_DIR_ENTRY,
           MIA_FS_INDEX_TRANSFER,
           MIA_FS_INDEX_PATH2);
    printf("  control:   status:0x%02X last-error:0x%02X fatfs:%u lba:%lu req:%u result:%u dest:$%05lX\n",
           (unsigned)mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_STATUS],
           (unsigned)sd_last_error,
           (unsigned)sd_last_fatfs_result,
           (unsigned long)sd_control_lba(),
           (unsigned)sd_control_request_len(),
           (unsigned)sd_read_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_RESULT_LEN_L),
           (unsigned long)sd_control_dest_addr());
    printf("  file:      size:%lu pos:%lu\n",
           (unsigned long)sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_SIZE0),
           (unsigned long)sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FILE_POS0));
    printf("             mode:%u requested-open-mode:%u\n",
           (unsigned)(sel_valid ? sd_current_open_mode[sel] : MIA_FS_OPEN_READ),
           (unsigned)mem[MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_OPEN_MODE]);
    printf("  free:      clusters:%lu/%lu cluster-sectors:%u\n",
           (unsigned long)sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_FREE_CLUSTERS0),
           (unsigned long)sd_read_u32(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_TOTAL_CLUSTERS0),
           (unsigned)sd_read_u16(MIA_SD_CONTROL_OFFSET + MIA_SD_CONTROL_CLUSTER_SECTORS_L));
    printf("  service:   chunk:%u budget:%u us transfer-len:%lu\n",
           (unsigned)SD_JOB_CHUNK_SIZE,
           (unsigned)MIA_SD_SERVICE_BUDGET_US,
           (unsigned long)sd_control_transfer_len());
}

static void sd_configure_indexes(void) {
    sd_configure_index(MIA_SD_INDEX_CONTROL, MIA_SD_CONTROL_OFFSET, MIA_SD_CONTROL_SIZE);
    sd_configure_index(MIA_SD_INDEX_SECTOR, MIA_SD_SECTOR_OFFSET, MIA_SD_SECTOR_SIZE);
    sd_configure_index(MIA_FS_INDEX_PATH, MIA_FS_PATH_OFFSET, MIA_FS_PATH_SIZE);
    sd_configure_index(MIA_FS_INDEX_DIR_ENTRY, MIA_FS_DIR_ENTRY_OFFSET, MIA_FS_DIR_ENTRY_SIZE);
    sd_configure_index(MIA_FS_INDEX_TRANSFER, MIA_FS_TRANSFER_OFFSET, MIA_FS_TRANSFER_SIZE);
    sd_configure_index(MIA_FS_INDEX_PATH2, MIA_FS_PATH2_OFFSET, MIA_FS_PATH2_SIZE);
}

static void sd_configure_index(uint8_t index_id, uint32_t start, uint32_t length) {
    idx[index_id].current_addr = start;
    idx[index_id].default_addr = start;
    idx[index_id].limit_addr = start + length;
    idx[index_id].step = 1u;
    idx[index_id].flags = (1u << IDX_FLAG_R_STP_ENA) |
                          (1u << IDX_FLAG_W_STP_ENA) |
                          (1u << IDX_FLAG_WRAP_ENA);
    idx[index_id].reserved = 0;
}
