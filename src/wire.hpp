#pragma once
#include "pulseroute/pulse.hpp"
#include <span>

namespace pulse::detail {
// Borrowed payload, valid only while the original wire buffer is unchanged.
struct PacketView {
  uint32_t id;
  std::string_view data;
  Kind kind;
};
PacketView decode_view(std::string_view wire);
size_t encode_into(const Packet &packet, std::span<char> destination);
} // namespace pulse::detail
