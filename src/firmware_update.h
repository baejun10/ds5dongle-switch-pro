#ifndef FIRMWARE_UPDATE_H
#define FIRMWARE_UPDATE_H
#include <stdbool.h>
#include <stdint.h>

/* F6 commands 20 begin, 21 data, 22 verify, 23 cancel, 24 activate.
 * F9 payload bytes 2..10: state, received LE32, total LE32.
 * Only activate may change the boot partition. All flash work is deferred. */
enum fw_update_state { FW_IDLE, FW_ERASING, FW_RECEIVING, FW_VERIFYING,
                       FW_READY, FW_COMMITTED, FW_PENDING=7 };
enum fw_update_error { FW_BAD_REQUEST=1, FW_UNSUPPORTED, FW_STORAGE,
                       FW_ORDER, FW_CHECKSUM, FW_IMAGE, FW_TIMEOUT };
struct fw_update_io {
    bool (*open)(uint32_t size);
    bool (*erase)(uint32_t offset);
    bool (*write)(uint32_t offset, const uint8_t *data, unsigned size);
    bool (*read)(uint32_t offset, uint8_t *data, unsigned size);
    bool (*activate)(uint32_t size);
};
struct fw_update {
    uint8_t state;
    uint32_t total, received, expected_crc, erase_offset, verify_offset, crc, touched_ms;
};
uint32_t fw_update_crc(uint32_t crc, const uint8_t *data, unsigned size);
void fw_update_command(struct fw_update *s, const struct fw_update_io *io,
                       const uint8_t *data, unsigned size, uint32_t now);
void fw_update_tick(struct fw_update *s, const struct fw_update_io *io, uint32_t now);
bool fw_update_active(const struct fw_update *s);
/* Hardware adapter: copy one request in ISR; process and publish in USB task. */
void firmware_update_submit(const uint8_t *data, unsigned size);
bool firmware_update_process(void);
void firmware_update_status(uint8_t out[9]);
bool firmware_update_supported(void);
bool firmware_update_busy(void);
#endif
