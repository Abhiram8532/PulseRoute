#pragma once

#include "pulseroute/network.hpp"
#include "wire.hpp"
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
public:
  static constexpr unsigned slots = 16;

private:
  // mmsghdr needs a contiguous descriptor array. Each entry owns a fixed
  // address and wire slot, so queued writes survive peer deletion.
  struct Batch {
    std::array<UdpAddress, slots> addresses;
    std::array<std::array<char, 12 + max_payload>, slots> buffers;
    std::array<iovec, slots> vectors;
    std::array<mmsghdr, slots> messages{};
    Batch();
  };
  Batch rx_, tx_;
  unsigned queued_ = 0;
  int fd_;
  UdpAddress local_;

public:
  explicit UdpSocket(const Address &address,
                     const std::optional<std::string> &wireguard = {});
  UdpSocket(const UdpSocket &) = delete;
  UdpSocket &operator=(const UdpSocket &) = delete;
  ~UdpSocket();
  int family() const { return local_.address.ss_family; }
  int fd() const { return fd_; }
  Address local() const { return local_.display(); }
  UdpAddress destination(const Address &address) const;
  void enqueue(const UdpAddress &target, const Packet &packet);
  void flush();
  unsigned receive_batch(unsigned remaining);
  const UdpAddress &source(unsigned i) const { return rx_.addresses.at(i); }
  detail::PacketView packet(unsigned i) const;
};
} // namespace pulse::detail
