#include "network_socket.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cstring>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <system_error>
#include <unistd.h>

namespace pulse::detail {
namespace {
void checked(int result, const char *operation) {
  if (result < 0)
    throw std::system_error(errno, std::generic_category(), operation);
}
// Resolve the bound device, then require the kernel's link kind. A name like
// "wg0" alone says nothing about how the host protects the traffic.
void bind_wireguard(int fd, const std::string &name) {
  if (name.empty() || name.size() >= IFNAMSIZ || name.find('\0') != name.npos)
    throw std::invalid_argument("invalid WireGuard interface");
  checked(setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, name.c_str(),
                     name.size() + 1),
          "bind WireGuard device");
  int index = 0;
  socklen_t length = sizeof(index);
  checked(getsockopt(fd, SOL_SOCKET, SO_BINDTOIFINDEX, &index, &length),
          "get bound interface");
  if (!index)
    throw std::runtime_error("socket is not bound to a device");

  struct LinkQuery {
    nlmsghdr header{};
    ifinfomsg link{};
  } query;
  query.header.nlmsg_len = NLMSG_LENGTH(sizeof(ifinfomsg));
  query.header.nlmsg_type = RTM_GETLINK;
  query.header.nlmsg_flags = NLM_F_REQUEST;
  query.header.nlmsg_seq = 1;
  query.link.ifi_index = index;
  struct Handle {
    int netlink;
    ~Handle() { close(netlink); }
  } route{socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE)};
  checked(route.netlink, "open NETLINK_ROUTE");
  sockaddr_nl kernel{};
  kernel.nl_family = AF_NETLINK;
  checked(sendto(route.netlink, &query, query.header.nlmsg_len, 0,
                 reinterpret_cast<sockaddr *>(&kernel), sizeof(kernel)),
          "query link kind");
  alignas(nlmsghdr) char buffer[16384];
  sockaddr_nl sender{};
  length = sizeof(sender);
  int n = recvfrom(route.netlink, buffer, sizeof(buffer), 0,
                   reinterpret_cast<sockaddr *>(&sender), &length);
  checked(n, "receive link kind");
  auto *header = reinterpret_cast<nlmsghdr *>(buffer);
  if (!sender.nl_pid && NLMSG_OK(header, n) &&
      header->nlmsg_type == RTM_NEWLINK &&
      header->nlmsg_len >= NLMSG_LENGTH(sizeof(ifinfomsg))) {
    auto *info = static_cast<ifinfomsg *>(NLMSG_DATA(header));
    int bytes = IFLA_PAYLOAD(header);
    for (auto *attr = IFLA_RTA(info); RTA_OK(attr, bytes);
         attr = RTA_NEXT(attr, bytes)) {
      if ((attr->rta_type & NLA_TYPE_MASK) != IFLA_LINKINFO)
        continue;
      int size = RTA_PAYLOAD(attr);
      for (auto *part = static_cast<rtattr *>(RTA_DATA(attr));
           RTA_OK(part, size); part = RTA_NEXT(part, size)) {
        constexpr char kind[] = "wireguard";
        if (info->ifi_index == index && part->rta_type == IFLA_INFO_KIND &&
            RTA_PAYLOAD(part) == sizeof(kind) &&
            !std::memcmp(RTA_DATA(part), kind, sizeof(kind)))
          return;
      }
    }
  }
  throw std::runtime_error("expected a kernel WireGuard interface");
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

UdpSocket::UdpSocket(const Address &address,
                     const std::optional<std::string> &wireguard)
    : local_(address) {
  const int family = local_.address.ss_family;
  fd_ = socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  checked(fd_, "socket");
  try {
    if (wireguard)
      bind_wireguard(fd_, *wireguard);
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
UdpSocket::Batch::Batch() {
  for (unsigned i = 0; i < slots; ++i) {
    vectors[i] = {buffers[i].data(), buffers[i].size()};
    auto &h = messages[i].msg_hdr;
    h.msg_iov = &vectors[i];
    h.msg_iovlen = 1;
    h.msg_name = &addresses[i].address;
    h.msg_namelen = sizeof(sockaddr_storage);
  }
}

void UdpSocket::enqueue(const UdpAddress &to, const Packet &p) {
  const auto i = queued_;
  tx_.vectors[i].iov_len = encode_into(p, tx_.buffers[i]);
  tx_.addresses[i] = to;
  tx_.messages[i].msg_hdr.msg_namelen = to.length;
  if (++queued_ == slots)
    flush();
}

void UdpSocket::flush() {
  const auto count = queued_;
  queued_ = 0;
  for (unsigned offset = 0; offset < count;) {
    int n = sendmmsg(fd_, tx_.messages.data() + offset, count - offset,
                     MSG_DONTWAIT);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && lost(errno)) {
      // Treat only this attempt as lost. A subsequent slot may be for a
      // different destination. Reliable traffic retains its normal retry.
      ++offset;
      continue;
    }
    checked(n, "sendmmsg");
    if (!n)
      throw std::runtime_error("sendmmsg made no progress");
    for (int j = 0; j < n; ++j)
      if (tx_.messages[offset + j].msg_len != tx_.vectors[offset + j].iov_len)
        throw std::runtime_error("short UDP send");
    offset += n;
  }
}
unsigned UdpSocket::receive_batch(unsigned remaining) {
  const unsigned count = std::min(slots, remaining);
  int n = recvmmsg(fd_, rx_.messages.data(), count, MSG_DONTWAIT, nullptr);
  if (n < 0 && (lost(errno) || errno == EINTR))
    return 0;
  checked(n, "recvmmsg");
  for (int i = 0; i < n; ++i) {
    auto &h = rx_.messages[i].msg_hdr;
    rx_.addresses[i].length = h.msg_namelen;
    h.msg_namelen = sizeof(sockaddr_storage);
  }
  return n;
}
PacketView UdpSocket::packet(unsigned i) const {
  const auto &frame = rx_.messages.at(i);
  if (frame.msg_hdr.msg_flags & MSG_TRUNC)
    throw std::invalid_argument("oversized datagram");
  return decode_view({rx_.buffers[i].data(), frame.msg_len});
}
} // namespace pulse::detail
