#ifndef PROTO_H
#define PROTO_H

#include <stdint.h>

#define PROTO_SOF0     0xAA
#define PROTO_SOF1     0x55
#define PROTO_VER      0x01
#define PROTO_TYPE_HB  0x01
#define PROTO_TYPE_CMD 0x02

int pack_heartbeat(uint8_t seq,uint8_t out[8]);
int pack_cmd(uint8_t seq, uint8_t pay, uint8_t out[9]);

#endif