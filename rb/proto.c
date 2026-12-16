#include "proto.h"

/*CRC16-CCITT 校验*/
static uint16_t crc16_ccitt(const uint8_t *p, uint8_t n)
{
    uint16_t crc = 0xFFFF;
    uint8_t i;

    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (i = 0; i < 8; i++) {
            if (crc & 0x8000)
                crc = (uint16_t)((crc << 1) ^ 0x1021);
            else
                crc = (uint16_t)(crc << 1);
        }
    }
    return crc;
}

int pack_heartbeat(uint8_t seq, uint8_t out[8])
{
    uint16_t crc;
    uint8_t body[4];
    body[0] = PROTO_VER;
    body[1] = PROTO_TYPE_HB;
    body[2] = seq;
    /*len*/
    body[3] = 0;
    crc = crc16_ccitt(body,4);
    out[0] = PROTO_SOF0;
    out[1] = PROTO_SOF1;
    out[2] = body[0];
    out[3] = body[1];
    out[4] = body[2];
    out[5] = body[3];
    out[6] = (uint8_t)(crc >> 8);
    out[7] = (uint8_t)(crc & 0xFF);
    return 8;
}
int pack_cmd(uint8_t seq, uint8_t pay, uint8_t out[9])
{
    uint16_t crc;
    uint8_t body[5];

    body[0] = PROTO_VER;
    body[1] = PROTO_TYPE_CMD;
    body[2] = seq;
    body[3] = 1;
    body[4] = pay;
    crc = crc16_ccitt(body, 5);

    out[0] = PROTO_SOF0;
    out[1] = PROTO_SOF1;
    out[2] = body[0];
    out[3] = body[1];
    out[4] = body[2];
    out[5] = body[3];
    out[6] = body[4];
    out[7] = (uint8_t)(crc >> 8);
    out[8] = (uint8_t)(crc & 0xFF);
    return 9;
}