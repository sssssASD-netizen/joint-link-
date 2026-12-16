#!/usr/bin/env bash
set -e # 任意命失败时退出

#取脚本所在的目录
cd "$(dirname "$0")"

echo "Building..."

gcc -Wall -Wextra -std=c11 -c proto.c -o out/proto.o
g++ -Wall -Wextra -std=c++17 main.cpp out/proto.o serial.cpp -o out/gateway


echo "Build completed."