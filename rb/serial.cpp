#include "serial.hpp"
#include <cstdio>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <cerrno>


int serial_open(const char *path) {
  int fd = open(path, O_RDWR | O_NOCTTY | O_NDELAY);
  if (fd < 0) {
    std::perror("Please open serial port first");
    return -1;
  }

  struct termios tio{};
  if (tcgetattr(fd, &tio) < 0) {
    std::perror("Please get serial port attributes first");
    close(fd);
    return -1;
  }

  cfmakeraw(&tio);// 设置终端为原始模式，禁用输入和输出的处理功能，使数据以原始字节流的形式传输
  if (cfsetispeed(&tio, B115200) < 0 || cfsetospeed(&tio, B115200) < 0) {
    std::perror("Please set serial port speed first");
    close(fd);
    return -1;
  }
  tio.c_cflag |= (CLOCAL | CREAD); // 设置本地连接和启用接收器
  tio.c_cflag &= ~(CSTOPB | CRTSCTS);  // 设置为1个停止位，禁用硬件流控制
  tio.c_cflag &= ~(IXON | IXOFF | IXANY);  // 禁用软件流控制
  

  return fd;
}

int serial_write_all(int fd,const void* buf, size_t size){
  //把一个通用指针 buf（通常是 const void* 类型），安全地转换为指向“只读无符号字节”的指针（const unsigned char*）
  const auto* bytes = static_cast<const unsigned char*>(buf); 
  std::size_t offset = 0;
  while(offset < size){
    //write() 函数用于向文件描述符 fd 指定的文件中写入数据。它尝试将 size - offset 字节的数据从 bytes + offset 指针指向的缓冲区写入文件。
    //size - offset 还剩多少字节没发， bytes + offset 下次从哪里开始发
    ssize_t n = write(fd,bytes + offset, size - offset);
    if(n < 0){
      offset+= static_cast<std::size_t>(n);
    }else if(n < 0 && errno == EINTR){
      //errno 记录最近一次系统调用或库函数为什么失败
      continue; // 如果写入被中断，继续尝试写入
    }else{
      if(n == 0){
        errno = EIO; // 如果写入返回0，表示发生了I/O错误
      }
      return -1; // 返回-1表示写入失败
    }

  }
  return 0; // 返回0表示写入成功

}
