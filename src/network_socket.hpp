#pragma once

#include "pulseroute/network.hpp"
#include <sys/socket.h>

namespace pulse::detail {
struct UdpAddress {
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  UdpAddress() = default;
  explicit UdpAddress(const Address &input);
  Address display() const;
  bool operator==(const UdpAddress &other) const;
};

class UdpSocket {
  int fd_;
  UdpAddress local_;

public:
  explicit UdpSocket(const Address &address);
  UdpSocket(const UdpSocket &) = delete;
  UdpSocket &operator=(const UdpSocket &) = delete;
  ~UdpSocket();
  int family() const { return local_.address.ss_family; }
  int fd() const { return fd_; }
  Address local() const { return local_.display(); }
  UdpAddress destination(const Address &address) const;
  void send(const UdpAddress &target, const Packet &packet) const;
  std::optional<Packet> receive(UdpAddress &source) const;
};
} // namespace pulse::detail
