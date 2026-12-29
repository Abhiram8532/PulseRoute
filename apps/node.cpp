#include "args.hpp"
#include <algorithm>
#include <iostream>
#include <poll.h>
#include <pulseroute/network.hpp>
#include <system_error>

using namespace pulse;

int main(int argc, char **argv) try {
  bool serve = argc == 4 && std::string_view(argv[1]) == "serve";
  bool request = argc == 5 && std::string_view(argv[1]) == "request";
  if (!serve && !request)
    throw std::invalid_argument(
        "pulse_node serve IP PORT | pulse_node request IP PORT TEXT");
  Address target{argv[2], uint16_t(number(argv[3], serve ? 0 : 1, 65535))};
  Address any{target.ip.find(':') == std::string::npos ? "0.0.0.0" : "::", 0};
  Node node(serve ? target : any, {.listen = serve,
                                   .reconnect = false,
                                   .policy = Policy::adaptive_v2,
                                   .scheduler = {.low_latency = true},
                                   .wireguard = wireguard_interface()});
  PeerId peer = 0;
  if (serve)
    std::cout << "READY " << node.local().port << std::endl;
  else {
    if (!*argv[4] || std::string_view(argv[4]).size() > network_max_message)
      throw std::invalid_argument("message outside supported size");
    peer = node.connect(target);
  }
  const auto end = Clock::now() + 10s;
  while (serve || Clock::now() < end) {
    for (auto &event : node.poll()) {
      if (serve) {
        if (event.type == EventType::message &&
            node.send(event.peer, event.delivery.payload,
                      {.stream = event.delivery.stream, .lifetime = 5s}) !=
                Admission::accepted)
          std::cerr << "Echo could not be queued for peer " << event.peer
                    << '\n';
        continue;
      }
      if (event.type == EventType::connected) {
        if (node.send(peer, argv[4], {.stream = 1, .lifetime = 5s}) !=
            Admission::accepted)
          throw std::runtime_error("request rejected");
      } else if (event.type == EventType::message) {
        if (event.delivery.stream != 1 || event.delivery.payload != argv[4])
          throw std::runtime_error("unexpected response");
        std::cout << event.delivery.payload << '\n';
        node.close(peer);
        return 0;
      } else
        throw std::runtime_error("session ended before reply");
    }
    const auto now = Clock::now();
    auto wake = std::min(node.wake(), now + 1s);
    if (!serve)
      wake = std::min(wake, end);
    if (wake <= now)
      continue;
    pollfd socket{node.native_handle(), POLLIN, 0};
    int wait = std::chrono::ceil<std::chrono::milliseconds>(wake - now).count();
    if (::poll(&socket, 1, wait) < 0 && errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "poll");
  }
  throw std::runtime_error("request timed out");
} catch (const std::exception &e) {
  std::cerr << e.what() << '\n';
  return 1;
}
