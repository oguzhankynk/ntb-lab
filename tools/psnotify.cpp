// SPDX-License-Identifier: MIT
// psnotify: both sides send N write_notify() to each other at the same time
// and check that every notification arrives, once and in order, with its
// data. Exercises pushseg's mailbox and credit path over NTB (many more
// notifications than mailbox slots, in both directions at once).
//
//   psnotify <config> <self-node> <peer-node> [count]
#include "pushseg/pushseg.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>

namespace {
// Value i goes to word i % kWords before notification i. The sender may run
// ahead and overwrite a word before we look, so a word must hold value i or
// a later one of the same residue: never an older one, never garbage.
constexpr std::uint64_t kWords = 512;
}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::cerr << "usage: psnotify <config> <self> <peer> [count]\n";
    return 2;
  }
  try {
    const pushseg::Config cfg = pushseg::Config::load(argv[1]);
    const auto self = static_cast<pushseg::NodeId>(std::strtoul(argv[2], nullptr, 10));
    const auto peer = static_cast<pushseg::NodeId>(std::strtoul(argv[3], nullptr, 10));
    const std::uint64_t count = argc > 4 ? std::strtoull(argv[4], nullptr, 10) : 5000;
    pushseg::Context ctx(cfg, self, "pingpong");
    pushseg::LocalSegment inbox = ctx.create_segment(2, 4096);
    inbox.publish();
    pushseg::Connection out = ctx.connect(peer, "pingpong", 0, 2, std::chrono::seconds(30));

    int bad = 0;
    std::thread sender([&] {
      for (std::uint64_t i = 1; i <= count; ++i) {
        const std::uint64_t v = i * 3 + self;
        if (out.write_notify((i % kWords) * 8, &v, sizeof(v), i) != pushseg::Status::kOk) {
          std::cerr << "write_notify " << i << " failed\n";
          ++bad;
          return;
        }
      }
    });
    std::uint64_t next = 1, got = 0;
    const auto t0 = std::chrono::steady_clock::now();
    while (next <= count) {
      pushseg::Event ev;
      if (inbox.wait_event(ev, std::chrono::seconds(10)) != pushseg::Status::kOk) {
        std::cerr << "no event after " << got << " notifications\n";
        ++bad;
        break;
      }
      if (ev.type != pushseg::EventType::kNotify) {
        continue;  // connect/disconnect
      }
      ++got;
      const std::uint64_t v = *inbox.at<std::uint64_t>((ev.imm % kWords) * 8);
      const std::uint64_t i = v >= peer ? (v - peer) / 3 : 0;
      if (ev.imm != next || (v - peer) % 3 != 0 || i % kWords != ev.imm % kWords || i < ev.imm) {
        std::cerr << "notification " << next << ": imm " << ev.imm << ", word holds " << v
                  << "\n";
        ++bad;
        break;
      }
      ++next;
    }
    sender.join();
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "received " << got << " of " << count << " in order, "
              << static_cast<long>(got / s) << " notifications/s\n";
    return bad == 0 ? 0 : 1;
  } catch (const pushseg::Error& e) {
    std::cerr << "psnotify: " << e.what() << "\n";
    return 1;
  }
}
