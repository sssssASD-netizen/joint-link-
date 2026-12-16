#!/usr/bin/env bash
set -e # 浠绘剰鍛戒护澶辫触鏃堕€€鍑?
# 鍒囧埌鑴氭湰鎵€鍦ㄧ洰褰?cd "$(dirname "$0")"
mkdir -p out

echo "Building..."

gcc -Wall -Wextra -std=c11 -c proto.c -o out/proto.o
g++ -Wall -Wextra -std=c++17 main.cpp serial.cpp status.cpp out/proto.o -o out/gateway

echo "Build completed."
