#pragma once 
#include <cstdlib>

int serial_open(const char* path);
int serial_write_all(int fd,const void* buf, size_t size);