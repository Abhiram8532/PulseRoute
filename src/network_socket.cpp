#include "network_socket.hpp"
#include <arpa/inet.h>
#include <cstring>
#include <system_error>
#include <unistd.h>

namespace pulse::detail {
namespace {
void checked(int result, const char *operation) {
  if (result < 0)
    throw std::system_error(errno, std::generic_category(), operation);
}
// A route outage or a full datagram buffer counts as a lost attempt.
// The other socket and unrelated sessions must keep making progress.
bool lost(int error) {
  return error == EAGAIN || error == ENOBUFS || error == ENETUNREACH ||
         error == EHOSTUNREACH || error == ENETDOWN || error == EHOSTDOWN ||
         error == ECONNREFUSED || error == EADDRNOTAVAIL;
}
} // namespace
UdpAddress::UdpAddress(const Address &input) {
  if (input.ip.find('\0') != std::string::npos)
    throw std::invalid_argument("invalid IP literal");
  sockaddr_in v4{};
  sockaddr_in6 v6{};
  if (inet_pton(AF_INET, input.ip.c_str(), &v4.sin_addr) == 1) {
    v4.sin_family = AF_INET;
    v4.sin_port = htons(input.port);
    length = sizeof(v4);
    std::memcpy(&address, &v4, length);
  } else if (inet_pton(AF_INET6, input.ip.c_str(), &v6.sin6_addr) == 1 &&
             !IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr)) {
    v6.sin6_family = AF_INET6;
    v6.sin6_port = htons(input.port);
    length = sizeof(v6);
    std::memcpy(&address, &v6, length);
  } else {
    throw std::invalid_argument("expected an IPv4 or IPv6 literal");
  }
}
Address UdpAddress::display() const {
  char ip[INET6_ADDRSTRLEN];
  if (address.ss_family == AF_INET) {
    const auto &v4 = reinterpret_cast<const sockaddr_in &>(address);
    return {inet_ntop(AF_INET, &v4.sin_addr, ip, sizeof ip),
            ntohs(v4.sin_port)};
  }
  const auto &v6 = reinterpret_cast<const sockaddr_in6 &>(address);
  return {inet_ntop(AF_INET6, &v6.sin6_addr, ip, sizeof ip),
          ntohs(v6.sin6_port)};
}
bool UdpAddress::operator==(const UdpAddress &other) const {
  if (address.ss_family != other.address.ss_family)
    return false;
  if (address.ss_family == AF_INET) {
    const auto &a = reinterpret_cast<const sockaddr_in &>(address);
    const auto &b = reinterpret_cast<const sockaddr_in &>(other.address);
    return a.sin_port == b.sin_port && a.sin_addr.s_addr == b.sin_addr.s_addr;
  }
  const auto &a = reinterpret_cast<const sockaddr_in6 &>(address);
  const auto &b = reinterpret_cast<const sockaddr_in6 &>(other.address);
  return a.sin6_port == b.sin6_port && a.sin6_scope_id == b.sin6_scope_id &&
         IN6_ARE_ADDR_EQUAL(&a.sin6_addr, &b.sin6_addr);
}

UdpSocket::UdpSocket(const Address &address) : local_(address) {
  const int family = local_.address.ss_family;
  fd_ = socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  checked(fd_, "socket");
  try {
    const int one = 1;
    if (family == AF_INET6)
      checked(setsockopt(fd_, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)),
              "IPV6_V6ONLY");
    auto addr = reinterpret_cast<sockaddr *>(&local_.address);
    checked(bind(fd_, addr, local_.length), "bind");
    checked(getsockname(fd_, addr, &local_.length), "getsockname");
  } catch (...) {
    close(fd_);
    throw;
  }
}
UdpSocket::~UdpSocket() { close(fd_); }

UdpAddress UdpSocket::destination(const Address &address) const {
  UdpAddress remote(address);
  if (!address.port || remote.address.ss_family != local_.address.ss_family ||
      remote.display().ip == "0.0.0.0" || remote.display().ip == "::")
    throw std::invalid_argument(
        "missing remote address, port or matching address family");
  return remote;
}
void UdpSocket::send(const UdpAddress &to, const Packet &packet) const {
  const auto wire = encode(packet);
  ssize_t n;
  do {
    n = sendto(fd_, wire.data(), wire.size(), 0,
               reinterpret_cast<const sockaddr *>(&to.address), to.length);
  } while (n < 0 && errno == EINTR);
  if (n < 0 && lost(errno))
    return;
  checked(n, "sendto");
  if (size_t(n) != wire.size())
    throw std::runtime_error("short UDP send");
}
std::optional<Packet> UdpSocket::receive(UdpAddress &source) const {
  std::array<char, max_payload + 13> buf;
  auto n =
      recvfrom(fd_, buf.data(), buf.size(), 0,
               reinterpret_cast<sockaddr *>(&source.address), &source.length);
  if (n < 0 && (lost(errno) || errno == EINTR))
    return {};
  checked(n, "recvfrom");
  return decode({buf.data(), size_t(n)});
}
} // namespace pulse::detail
