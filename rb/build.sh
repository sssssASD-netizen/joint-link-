#!/usr/bin/env bash
set -e

cd "$(dirname "$0")"
mkdir -p out

echo "Building..."

gcc -Wall -Wextra -std=c11 -I../protocol -c ../protocol/proto.c -o out/proto.o
g++ -Wall -Wextra -std=c++17 -I../protocol main.cpp serial.cpp status.cpp tcp_server.cpp out/proto.o -o out/gateway

echo "Build completed."
