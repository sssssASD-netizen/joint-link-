#ifndef JOINT_LINK_PROTO_H
#define JOINT_LINK_PROTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 帧头与版本 */
#define PROTO_SOF0         0xAAu
#define PROTO_SOF1         0x55u
#define PROTO_VER          0x01u
#define PROTO_MAX_PAYLOAD  16u
#define PROTO_OVERHEAD     8u /* SOF(2) + VER(1) + TYPE(1) + SEQ(1) + LEN(1) + CRC(2) */

/* 下行命令类型 */
#define PROTO_TYPE_HB          0x01u
#define PROTO_TYPE_ENABLE      0x02u
#define PROTO_TYPE_TARGET      0x03u
#define PROTO_TYPE_CLEAR_FAULT 0x04u

/* 兼容旧名称 */
#define PROTO_TYPE_CMD         PROTO_TYPE_ENABLE

/* 控制模式 */
typedef enum {
    CTRL_MODE_OPEN_LOOP = 0u, /* target: -999..+999 占空比 */
    CTRL_MODE_POSITION  = 1u, /* target: 0.01 deg (cdeg) */
    CTRL_MODE_VELOCITY  = 2u  /* target: 0.01 deg/s */
} CtrlMode;

/* 安全状态机状态 */
typedef enum {
    JOINT_STATE_INIT  = 0u,
    JOINT_STATE_SAFE  = 1u,
    JOINT_STATE_RUN   = 2u,
    JOINT_STATE_FAULT = 3u
} JointState;

/* 故障码位图（fault_mask） */
#define FAULT_NONE              0x0000u
#define FAULT_HEARTBEAT_TIMEOUT 0x0001u
#define FAULT_ESTOP_KEY         0x0002u
#define FAULT_SOFT_LIMIT        0x0004u
#define FAULT_STALL_OR_ENCODER  0x0008u
#define FAULT_CMD_INVALID       0x0010u

/* 帧长度常量 */
#define PROTO_LEN_HB          8u
#define PROTO_LEN_ENABLE      9u
#define PROTO_LEN_TARGET      13u /* 8 + 1(mode) + 4(int32 target) */
#define PROTO_LEN_CLEAR_FAULT 8u

/* 解码后的通用帧结构 */
typedef struct {
    uint8_t ver;
    uint8_t type;
    uint8_t seq;
    uint8_t len;
    uint8_t payload[PROTO_MAX_PAYLOAD];
} ProtoFrame;

/* 流式逐字节解码器状态机（适用于 MCU 串口中断或 Linux 读缓冲） */
typedef struct {
    uint8_t state;
    uint8_t pay_idx;
    uint8_t crc_hi;
    ProtoFrame frame;
} ProtoParser;

/* CRC16-CCITT (poly=0x1021, init=0xFFFF) */
uint16_t proto_crc16_ccitt(const uint8_t *data, size_t len);

/* 下行组帧接口（返回帧总字节数） */
int pack_heartbeat(uint8_t seq, uint8_t out[PROTO_LEN_HB]);
int pack_enable(uint8_t seq, uint8_t enable, uint8_t out[PROTO_LEN_ENABLE]);
int pack_cmd(uint8_t seq, uint8_t pay, uint8_t out[PROTO_LEN_ENABLE]);
int pack_target(uint8_t seq, uint8_t mode, int32_t target, uint8_t out[PROTO_LEN_TARGET]);
int pack_clear_fault(uint8_t seq, uint8_t out[PROTO_LEN_CLEAR_FAULT]);

/* 载荷解析辅助接口 */
int proto_decode_target(const ProtoFrame *frame, uint8_t *mode, int32_t *target);

/* 流式解码接口：每喂入 1 字节，若收到完整且 CRC 合法的帧则返回 1 并写入 out_frame */
void proto_parser_init(ProtoParser *parser);
int proto_parser_feed(ProtoParser *parser, uint8_t byte, ProtoFrame *out_frame);

#ifdef __cplusplus
}
#endif

#endif /* JOINT_LINK_PROTO_H */
