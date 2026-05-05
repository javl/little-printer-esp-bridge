#pragma once
#include <stdint.h>
#include <stddef.h>

/* Zigbee / ZCL constants — mirror zigbee.py lines 22-30 */
#define PROFILE_ID         0xC000
#define CLUSTER_ID         0xFF00
#define ZB_ENDPOINT        1
#define MANUFACTURER_ID    0x1002
#define ZCL_FRAME_CONTROL  0x05   /* cluster-specific | mfr-specific | client→server */
#define ZCL_CMD_ID         0x01
#define ZCL_HEADER_LEN     6      /* FC(1) + mfr_id(2) + seq(1) + cmd(1) + block_id(1) */

#define MAX_BLOCK_SIZE     512

/* Device event codes */
#define EVENT_HEARTBEAT    0x0001
#define EVENT_DID_PRINT    0x0002
#define EVENT_DID_POWER_ON 0x0003
#define EVENT_CMD_RESPONSE 0x0080

/* ZCL ACK return code: success */
#define ZCL_RETURN_OK      0x00

/*
 * Build a ZCL frame into `out`. Returns total length written.
 * out must be at least ZCL_HEADER_LEN + data_len bytes.
 */
size_t build_zcl_frame(uint8_t block_id, const uint8_t *data, size_t data_len,
                       uint8_t zcl_seq, uint8_t *out);

/*
 * Split `data` of `len` bytes into 512-byte blocks.
 * `block_offsets[i]` = pointer into data for block i.
 * `block_sizes[i]`   = byte count for block i.
 * Returns number of blocks (max_blocks is a safety cap; caller must ensure array is large enough).
 */
int split_into_blocks(const uint8_t *data, size_t len,
                      const uint8_t **block_offsets, size_t *block_sizes, int max_blocks);
