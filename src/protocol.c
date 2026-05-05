#include "protocol.h"
#include <string.h>

size_t build_zcl_frame(uint8_t block_id, const uint8_t *data, size_t data_len,
                       uint8_t zcl_seq, uint8_t *out)
{
    out[0] = ZCL_FRAME_CONTROL;
    out[1] = MANUFACTURER_ID & 0xFF;
    out[2] = (MANUFACTURER_ID >> 8) & 0xFF;
    out[3] = zcl_seq;
    out[4] = ZCL_CMD_ID;
    out[5] = block_id;
    memcpy(&out[6], data, data_len);
    return ZCL_HEADER_LEN + data_len;
}

int split_into_blocks(const uint8_t *data, size_t len,
                      const uint8_t **block_offsets, size_t *block_sizes, int max_blocks)
{
    int n = 0;
    size_t offset = 0;
    while (offset < len && n < max_blocks) {
        block_offsets[n] = data + offset;
        size_t remaining = len - offset;
        block_sizes[n] = remaining < MAX_BLOCK_SIZE ? remaining : MAX_BLOCK_SIZE;
        offset += block_sizes[n];
        n++;
    }
    return n;
}
