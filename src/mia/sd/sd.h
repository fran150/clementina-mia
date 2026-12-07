#ifndef _MIA_SD_SD_H_
#define _MIA_SD_SD_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MIA_SD_STATE_OFFSET 0x13000u
#define MIA_SD_CONTROL_OFFSET MIA_SD_STATE_OFFSET
#define MIA_SD_CONTROL_SIZE 0x40u
#define MIA_SD_SECTOR_OFFSET 0x13040u
#define MIA_SD_SECTOR_SIZE 512u
#define MIA_FS_PATH_OFFSET 0x13240u
#define MIA_FS_PATH_SIZE 256u
#define MIA_FS_DIR_ENTRY_OFFSET 0x13340u
#define MIA_FS_DIR_ENTRY_SIZE 256u
#define MIA_FS_TRANSFER_OFFSET 0x13440u
#define MIA_FS_TRANSFER_SIZE 0x07C0u

#define MIA_SD_VERSION 7u

// Number of concurrent file handles. Each FS_OPEN/FS_READ/FS_WRITE/FS_SEEK/
// FS_SYNC/FS_CLOSE acts on whichever slot SD_HANDLE_SELECT names (0..N-1);
// BASIC-visible file numbers map directly onto these slots, one-to-one, with
// no allocator in between. The directory cursor (FS_OPENDIR/FS_READDIR) and
// the whole-file load/save jobs are unaffected - both stay singular, as
// before.
#define MIA_SD_MAX_HANDLES 16u

#define MIA_SD_CONTROL_VERSION 0x00u
#define MIA_SD_CONTROL_STATUS 0x01u
#define MIA_SD_CONTROL_LAST_ERROR 0x02u
#define MIA_SD_CONTROL_CARD_TYPE 0x03u
#define MIA_SD_CONTROL_LBA0 0x04u
#define MIA_SD_CONTROL_LBA1 0x05u
#define MIA_SD_CONTROL_LBA2 0x06u
#define MIA_SD_CONTROL_LBA3 0x07u
#define MIA_SD_CONTROL_REQUEST_LEN_L 0x08u
#define MIA_SD_CONTROL_REQUEST_LEN_H 0x09u
#define MIA_SD_CONTROL_RESULT_LEN_L 0x0Au
#define MIA_SD_CONTROL_RESULT_LEN_H 0x0Bu
#define MIA_SD_CONTROL_DEST_ADDR_L 0x0Cu
#define MIA_SD_CONTROL_DEST_ADDR_M 0x0Du
#define MIA_SD_CONTROL_DEST_ADDR_H 0x0Eu
#define MIA_SD_CONTROL_FILE_HANDLE 0x0Fu
#define MIA_SD_CONTROL_OPEN_MODE 0x10u
#define MIA_SD_CONTROL_EOF 0x11u
#define MIA_SD_CONTROL_FATFS_RESULT 0x12u
#define MIA_SD_CONTROL_FLAGS 0x13u
#define MIA_SD_CONTROL_CARD_SECTORS0 0x14u
#define MIA_SD_CONTROL_CARD_SECTORS1 0x15u
#define MIA_SD_CONTROL_CARD_SECTORS2 0x16u
#define MIA_SD_CONTROL_CARD_SECTORS3 0x17u
#define MIA_SD_CONTROL_FILE_SIZE0 0x18u
#define MIA_SD_CONTROL_FILE_SIZE1 0x19u
#define MIA_SD_CONTROL_FILE_SIZE2 0x1Au
#define MIA_SD_CONTROL_FILE_SIZE3 0x1Bu
#define MIA_SD_CONTROL_FILE_POS0 0x1Cu
#define MIA_SD_CONTROL_FILE_POS1 0x1Du
#define MIA_SD_CONTROL_FILE_POS2 0x1Eu
#define MIA_SD_CONTROL_FILE_POS3 0x1Fu
#define MIA_SD_CONTROL_FREE_CLUSTERS0 0x20u
#define MIA_SD_CONTROL_FREE_CLUSTERS1 0x21u
#define MIA_SD_CONTROL_FREE_CLUSTERS2 0x22u
#define MIA_SD_CONTROL_FREE_CLUSTERS3 0x23u
#define MIA_SD_CONTROL_TOTAL_CLUSTERS0 0x24u
#define MIA_SD_CONTROL_TOTAL_CLUSTERS1 0x25u
#define MIA_SD_CONTROL_TOTAL_CLUSTERS2 0x26u
#define MIA_SD_CONTROL_TOTAL_CLUSTERS3 0x27u
#define MIA_SD_CONTROL_CLUSTER_SECTORS_L 0x28u
#define MIA_SD_CONTROL_CLUSTER_SECTORS_H 0x29u
#define MIA_SD_CONTROL_TRANSFER_LEN0 0x2Au
#define MIA_SD_CONTROL_TRANSFER_LEN1 0x2Bu
#define MIA_SD_CONTROL_TRANSFER_LEN2 0x2Cu
#define MIA_SD_CONTROL_TRANSFER_LEN3 0x2Du
#define MIA_SD_CONTROL_HANDLE_SELECT 0x2Eu
// FS_LOAD_PART (protocol 7). SD_TRANSFER_LEN holds the bytes per row; with
// PART_ROWS 0 the command loads one contiguous run.
#define MIA_SD_CONTROL_PART_OFFSET0 0x30u
#define MIA_SD_CONTROL_PART_ROWS_L 0x34u
#define MIA_SD_CONTROL_PART_FILE_STRIDE0 0x36u
#define MIA_SD_CONTROL_PART_RAM_STRIDE_L 0x3Au

#define MIA_SD_STATUS_PRESENT     (1u << 0)
#define MIA_SD_STATUS_INITIALIZED (1u << 1)
#define MIA_SD_STATUS_MOUNTED     (1u << 2)
#define MIA_SD_STATUS_BUSY        (1u << 3)
#define MIA_SD_STATUS_FILE_OPEN   (1u << 4)
#define MIA_SD_STATUS_DIR_OPEN    (1u << 5)
#define MIA_SD_STATUS_EOF         (1u << 6)
#define MIA_SD_STATUS_ERROR       (1u << 7)

#define MIA_SD_CARD_NONE 0u
#define MIA_SD_CARD_SD_V1 1u
#define MIA_SD_CARD_SD_V2 2u
#define MIA_SD_CARD_SDHC 3u

#define MIA_FS_OPEN_READ 0u
#define MIA_FS_OPEN_WRITE_CREATE 1u
#define MIA_FS_OPEN_WRITE_APPEND 2u
#define MIA_FS_OPEN_READ_WRITE 3u

#define MIA_FS_DIR_ATTR 0x00u
#define MIA_FS_DIR_NAME_LEN 0x01u
#define MIA_FS_DIR_RESERVED0 0x02u
#define MIA_FS_DIR_RESERVED1 0x03u
#define MIA_FS_DIR_SIZE0 0x04u
#define MIA_FS_DIR_SIZE1 0x05u
#define MIA_FS_DIR_SIZE2 0x06u
#define MIA_FS_DIR_SIZE3 0x07u
#define MIA_FS_DIR_DATE_L 0x08u
#define MIA_FS_DIR_DATE_H 0x09u
#define MIA_FS_DIR_TIME_L 0x0Au
#define MIA_FS_DIR_TIME_H 0x0Bu
#define MIA_FS_DIR_NAME 0x0Cu

#define MIA_SD_INDEX_CONTROL 0xE0u
#define MIA_SD_INDEX_SECTOR 0xE1u
#define MIA_FS_INDEX_PATH 0xE2u
#define MIA_FS_INDEX_DIR_ENTRY 0xE3u
#define MIA_FS_INDEX_TRANSFER 0xE4u
#define MIA_FS_INDEX_PATH2 0xE5u

#define MIA_FS_PATH2_OFFSET MIA_FS_TRANSFER_OFFSET
#define MIA_FS_PATH2_SIZE MIA_FS_PATH_SIZE

#define MIA_CMD_SD_INIT 0x70u
#define MIA_CMD_SD_READ_SECTOR 0x71u
#define MIA_CMD_SD_WRITE_SECTOR 0x72u
#define MIA_CMD_SD_GET_INFO 0x73u

#define MIA_CMD_FS_MOUNT 0x78u
#define MIA_CMD_FS_OPENDIR 0x79u
#define MIA_CMD_FS_READDIR 0x7Au
#define MIA_CMD_FS_OPEN 0x7Bu
#define MIA_CMD_FS_READ 0x7Cu
#define MIA_CMD_FS_CLOSE 0x7Du
#define MIA_CMD_FS_LOAD_TO_MIA_RAM 0x7Eu
#define MIA_CMD_FS_WRITE 0x7Fu
#define MIA_CMD_FS_SYNC 0x80u
#define MIA_CMD_FS_SEEK 0x81u
#define MIA_CMD_FS_STAT 0x82u
#define MIA_CMD_FS_MKDIR 0x83u
#define MIA_CMD_FS_DELETE 0x84u
#define MIA_CMD_FS_RENAME 0x85u
#define MIA_CMD_FS_GET_FREE 0x86u
#define MIA_CMD_FS_SAVE_FROM_MIA_RAM 0x87u
#define MIA_CMD_FS_CHDIR 0x88u
#define MIA_CMD_FS_FILE_INFO 0x89u
#define MIA_CMD_FS_LOAD_PART 0x8Au

void mia_sd_init(void);
void mia_sd_reset_runtime_state(void);
void mia_sd_service(void);

// Sets the function a card wait inside mia_sd_service runs once it has spun for
// MIA_SD_WAIT_SERVICE_AFTER_US, such as a write's busy time. It runs on its own
// 4 KB stack and must not touch the card or SD state. NULL turns it off.
void mia_sd_set_wait_service(void (*service)(void));

// The wait service's stack: its size, and the deepest it has gone since boot
// (status sys).
uint32_t mia_sd_wait_stack_size(void);
uint32_t mia_sd_wait_stack_peak(void);

// Queues a 6502 SD/FS command. While another one is pending or running it is
// dropped (ERROR_SD_BUSY), and the running one then reports ERROR_SD_BUSY
// unless it fails on its own, so a program waiting on either never reads the
// drop as success.
bool mia_sd_request(uint8_t command);
// The same for the USB console's commands: a dropped one is only refused.
bool mia_sd_console_request(uint8_t command);

// Sets up the SD pins with the card deselected. main() calls it first thing,
// so the card is not left selected while the rest of boot runs.
void mia_sd_prepare_pins(void);

bool mia_sd_card_init(void);
// True when the card is initialized and still answers SEND_STATUS.
bool mia_sd_card_still_ready(void);
bool mia_sd_block_read(uint32_t lba, uint8_t *buffer);
bool mia_sd_block_write(uint32_t lba, const uint8_t *buffer);
bool mia_sd_is_initialized(void);
uint8_t mia_sd_card_type(void);
uint32_t mia_sd_sector_count(void);

// Console file output, for the `dump` command. These run on core 0 from the
// console, between SD service steps, and return NULL on success or a short
// reason on failure. Open refuses while a 6502 SD request or load/save job is
// running. If the 6502 has not mounted the card, open mounts it and close
// unmounts it again, so the 6502 still sees the filesystem as it left it.
// The path is relative to the current directory, as for the 6502's commands.
// Card waits run the SD wait service, so Wi-Fi and video keep going.
const char *mia_sd_console_open(const char *path);
const char *mia_sd_console_write(const void *data, uint32_t length);
const char *mia_sd_console_close(void);

void mia_sd_print_summary(void);
void mia_sd_print_status(void);

typedef enum {
    MIA_SD_BOOT_FILE_OK,
    MIA_SD_BOOT_FILE_NO_CARD,
    MIA_SD_BOOT_FILE_MISSING,
    MIA_SD_BOOT_FILE_TOO_LARGE,
    MIA_SD_BOOT_FILE_READ_ERROR,
} mia_sd_boot_file_result_t;

// Reads a whole small file into buffer during boot, before mia_init(). Mounts
// the card for the read and unmounts it again, so the 6502 still starts with
// the filesystem unmounted. *out_length gets the number of bytes read.
mia_sd_boot_file_result_t mia_sd_read_boot_file(const char *path, uint8_t *buffer,
                                                size_t size, size_t *out_length);

#endif
