#include "proto.h"

#include <string.h>

enum {
    PS_SOF0 = 0,
    PS_SOF1,
    PS_VER,
    PS_TYPE,
    PS_SEQ,
    PS_LEN,
    PS_PAY,
    PS_CRC0,
    PS_CRC1
};

// [硬件可靠性] 真实 TX/RX 铜线上可能因电机电刷/PWM 干扰出现位翻转。
// CRC16-CCITT (0x1021) 用于在软件层过滤被电磁噪声篡改的坏帧，防止错误目标值驱动电机。
uint16_t proto_crc16_ccitt(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFFu;
    size_t i;
    uint8_t bit;

    for (i = 0; i < len; ++i) {
        crc ^= (uint16_t)data[i] << 8;
        for (bit = 0; bit < 8u; ++bit) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

static int pack_frame(uint8_t type, uint8_t seq,
                      const uint8_t *payload, uint8_t len,
                      uint8_t *out)
{
    uint16_t crc;

    out[0] = PROTO_SOF0;
    out[1] = PROTO_SOF1;
    out[2] = PROTO_VER;
    out[3] = type;
    out[4] = seq;
    out[5] = len;
    if (len > 0u && payload != NULL) {
        memcpy(&out[6], payload, len);
    }

    crc = proto_crc16_ccitt(&out[2], (size_t)(4u + len));
    // CRC 在物理线路上按大端发送（高字节先出现在 TX 引脚波形里，低字节后出）。
    out[6u + len] = (uint8_t)(crc >> 8);
    out[7u + len] = (uint8_t)(crc & 0xFFu);
    return (int)(PROTO_OVERHEAD + len);
}

int pack_heartbeat(uint8_t seq, uint8_t out[PROTO_LEN_HB])
{
    return pack_frame(PROTO_TYPE_HB, seq, NULL, 0u, out);
}

int pack_enable(uint8_t seq, uint8_t enable, uint8_t out[PROTO_LEN_ENABLE])
{
    uint8_t pay = enable ? 1u : 0u;
    return pack_frame(PROTO_TYPE_ENABLE, seq, &pay, 1u, out);
}

int pack_cmd(uint8_t seq, uint8_t pay, uint8_t out[PROTO_LEN_ENABLE])
{
    return pack_enable(seq, pay, out);
}

int pack_target(uint8_t seq, uint8_t mode, int32_t target, uint8_t out[PROTO_LEN_TARGET])
{
    uint8_t payload[5];
    uint32_t u = (uint32_t)target;

    // [字节序] payload 里的 32 位目标值按小端拆解（低字节先上 TX 线，高字节后出），
    // 与 STM32 Cortex-M3 和树莓派 ARM64/x86 的原生内存字节序保持一致。
    payload[0] = mode;
    payload[1] = (uint8_t)(u & 0xFFu);
    payload[2] = (uint8_t)((u >> 8) & 0xFFu);
    payload[3] = (uint8_t)((u >> 16) & 0xFFu);
    payload[4] = (uint8_t)((u >> 24) & 0xFFu);
    return pack_frame(PROTO_TYPE_TARGET, seq, payload, 5u, out);
}

int pack_clear_fault(uint8_t seq, uint8_t out[PROTO_LEN_CLEAR_FAULT])
{
    return pack_frame(PROTO_TYPE_CLEAR_FAULT, seq, NULL, 0u, out);
}

int proto_decode_target(const ProtoFrame *frame, uint8_t *mode, int32_t *target)
{
    uint32_t u;

    if (frame == NULL || mode == NULL || target == NULL) {
        return 0;
    }
    if (frame->type != PROTO_TYPE_TARGET || frame->len != 5u) {
        return 0;
    }

    *mode = frame->payload[0];
    u = ((uint32_t)frame->payload[1])
      | ((uint32_t)frame->payload[2] << 8)
      | ((uint32_t)frame->payload[3] << 16)
      | ((uint32_t)frame->payload[4] << 24);
    *target = (int32_t)u;
    return 1;
}

void proto_parser_init(ProtoParser *parser)
{
    if (parser == NULL) {
        return;
    }
    memset(parser, 0, sizeof(*parser));
    parser->state = PS_SOF0;
}

// [软硬映射] 异步串口一次可能只触发 1 字节 RX 中断，也可能把两帧粘在一起读上来。
// 逐字节状态机不依赖“一次读齐整帧”，天然抗半包、粘包和上电毛刺字节。
int proto_parser_feed(ProtoParser *parser, uint8_t byte, ProtoFrame *out_frame)
{
    uint8_t crc_buf[4u + PROTO_MAX_PAYLOAD];
    uint16_t expected_crc;
    uint16_t got_crc;

    if (parser == NULL) {
        return 0;
    }

    switch (parser->state) {
    case PS_SOF0:
        if (byte == PROTO_SOF0) {
            parser->state = PS_SOF1;
        }
        break;

    case PS_SOF1:
        if (byte == PROTO_SOF1) {
            parser->state = PS_VER;
        } else if (byte != PROTO_SOF0) {
            parser->state = PS_SOF0;
        }
        break;

    case PS_VER:
        parser->frame.ver = byte;
        parser->state = PS_TYPE;
        break;

    case PS_TYPE:
        parser->frame.type = byte;
        parser->state = PS_SEQ;
        break;

    case PS_SEQ:
        parser->frame.seq = byte;
        parser->state = PS_LEN;
        break;

    case PS_LEN:
        if (byte > PROTO_MAX_PAYLOAD) {
            parser->state = PS_SOF0;
        } else {
            parser->frame.len = byte;
            parser->pay_idx = 0u;
            parser->state = (byte == 0u) ? PS_CRC0 : PS_PAY;
        }
        break;

    case PS_PAY:
        parser->frame.payload[parser->pay_idx++] = byte;
        if (parser->pay_idx >= parser->frame.len) {
            parser->state = PS_CRC0;
        }
        break;

    case PS_CRC0:
        parser->crc_hi = byte;
        parser->state = PS_CRC1;
        break;

    case PS_CRC1:
        parser->state = PS_SOF0;
        crc_buf[0] = parser->frame.ver;
        crc_buf[1] = parser->frame.type;
        crc_buf[2] = parser->frame.seq;
        crc_buf[3] = parser->frame.len;
        if (parser->frame.len > 0u) {
            memcpy(&crc_buf[4], parser->frame.payload, parser->frame.len);
        }
        expected_crc = proto_crc16_ccitt(crc_buf, (size_t)(4u + parser->frame.len));
        got_crc = (uint16_t)(((uint16_t)parser->crc_hi << 8) | byte);
        if (got_crc == expected_crc && parser->frame.ver == PROTO_VER) {
            if (out_frame != NULL) {
                *out_frame = parser->frame;
            }
            return 1;
        }
        break;

    default:
        parser->state = PS_SOF0;
        break;
    }

    return 0;
}
