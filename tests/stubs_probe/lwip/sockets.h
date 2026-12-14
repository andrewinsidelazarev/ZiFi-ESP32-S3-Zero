#pragma once

// Сокеты lwIP поверх Winsock — ровно в объёме src/net_probe.cpp и
// src/proxy_tunnel.cpp. Исходники прошивки остаются без единой правки под ПК;
// отличия Winsock закрыты здесь.

#include <winsock2.h>
#include <ws2tcpip.h>

// Библиотека сокетов Windows: общий сборщик тестов ключей компоновки не знает.
#pragma comment(lib, "ws2_32.lib")

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#ifndef O_NONBLOCK
#define O_NONBLOCK 0x4000
#endif
#ifndef F_GETFL
#define F_GETFL 3
#endif
#ifndef F_SETFL
#define F_SETFL 4
#endif

inline int lwip_socket(int domain, int type, int protocol) {
  static bool started = false;
  if (!started) {
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
    started = true;
  }
  const SOCKET handle = socket(domain, type, protocol);
  return handle == INVALID_SOCKET ? -1 : static_cast<int>(handle);
}

inline int lwip_close(int fd) {
  return closesocket(static_cast<SOCKET>(fd));
}

inline int fcntl(int fd, int command, int value = 0) {
  if (command == F_SETFL) {
    u_long mode = (value & O_NONBLOCK) != 0 ? 1 : 0;
    return ioctlsocket(static_cast<SOCKET>(fd), FIONBIO, &mode);
  }
  return 0;
}

inline int lwip_connect(int fd, const struct sockaddr* to, int length) {
  if (connect(static_cast<SOCKET>(fd), to, length) == 0) {
    return 0;
  }
  // Неблокирующее соединение «в пути» Winsock называет WSAEWOULDBLOCK.
  errno = WSAGetLastError() == WSAEWOULDBLOCK ? EINPROGRESS : ECONNREFUSED;
  return -1;
}

inline int lwip_setsockopt(int fd, int level, int option, const void* value,
                           int length) {
  if (level == SOL_SOCKET && option == SO_RCVTIMEO) {
    // У Winsock тайм-аут приёма — число миллисекунд, а не struct timeval.
    const struct timeval* wait = static_cast<const struct timeval*>(value);
    const DWORD ms =
        static_cast<DWORD>(wait->tv_sec * 1000 + wait->tv_usec / 1000);
    return setsockopt(static_cast<SOCKET>(fd), level, option,
                      reinterpret_cast<const char*>(&ms), sizeof(ms));
  }
  return setsockopt(static_cast<SOCKET>(fd), level, option,
                    static_cast<const char*>(value), length);
}

inline int getsockopt(int fd, int level, int option, int* value,
                      socklen_t* length) {
  return getsockopt(static_cast<SOCKET>(fd), level, option,
                    reinterpret_cast<char*>(value), length);
}

inline int lwip_sendto(int fd, const void* data, size_t length, int flags,
                       const struct sockaddr* to, int toLength) {
  return sendto(static_cast<SOCKET>(fd), static_cast<const char*>(data),
                static_cast<int>(length), flags, to, toLength);
}

inline int lwip_recvfrom(int fd, void* data, size_t length, int flags,
                         struct sockaddr* from, socklen_t* fromLength) {
  return recvfrom(static_cast<SOCKET>(fd), static_cast<char*>(data),
                  static_cast<int>(length), flags, from, fromLength);
}

// Неблокирующие send и recv: «пока нельзя» Winsock называет WSAEWOULDBLOCK,
// прошивка ждёт EAGAIN.
inline int lwip_send(int fd, const void* data, size_t length, int flags) {
  const int result = send(static_cast<SOCKET>(fd),
                          static_cast<const char*>(data),
                          static_cast<int>(length), flags);
  if (result < 0) {
    errno = WSAGetLastError() == WSAEWOULDBLOCK ? EAGAIN : ECONNRESET;
  }
  return result;
}

inline int lwip_recv(int fd, void* data, size_t length, int flags) {
  const int result = recv(static_cast<SOCKET>(fd), static_cast<char*>(data),
                          static_cast<int>(length), flags);
  if (result < 0) {
    errno = WSAGetLastError() == WSAEWOULDBLOCK ? EAGAIN : ECONNRESET;
  }
  return result;
}

// У lwIP отказ соединения делает сокет «готовым к записи», и причину говорит
// SO_ERROR. Winsock сообщает об отказе только в наборе исключений. Чтобы код
// прошивки шёл на ПК тем же путём, отказавшие сокеты переносятся в набор записи.
inline int zifiHostSelect(int count, fd_set* readable, fd_set* writable,
                          fd_set* failed, const struct timeval* wait) {
  if (writable == nullptr || failed != nullptr) {
    return select(count, readable, writable, failed, wait);
  }
  fd_set refused = *writable;
  const int result = select(count, readable, writable, &refused, wait);
  if (result > 0) {
    for (u_int index = 0; index < refused.fd_count; ++index) {
      FD_SET(refused.fd_array[index], writable);
    }
  }
  return result;
}
#define select zifiHostSelect
