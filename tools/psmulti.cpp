// SPDX-License-Identifier: MIT
// psmulti: several pushseg processes per node on one NTB link. Instance
// <inst> of app "multi" connects to every instance of the peer node and
// sends each one <count> write_notify(); it checks that every notification
// from every peer instance arrives, once and in order, with its data.
// Needs [backend.ntb] processes = <ninst> (see pushseg's ntb backend).
//
//   psmulti <config> <self-node> <peer-node> <ninst> <inst> [count]
#include "pushseg/pushseg.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <thread>
#include <vector>

namespace {
// Writer k owns words [k * kWords, (k + 1) * kWords) of our inbox. Value
// for notification i: i * 16 + k, at word i % kWords of that range. The
// writer may run ahead, so a word holds value i or a later one of the same
// residue: never an older one, never another writer's.
constexpr std::uint64_t kWords = 256;
constexpr std::uint64_t kTag = 16;
}  // namespace

int main(int argc, char** argv) {
  if (argc < 6) {
    std::cerr << "usage: psmulti <config> <self> <peer> <ninst> <inst> [count]\n";
    return 2;
  }
  try {
    const pushseg::Config cfg = pushseg::Config::load(argv[1]);
    const auto self = static_cast<pushseg::NodeId>(std::strtoul(argv[2], nullptr, 10));
    const auto peer = static_cast<pushseg::NodeId>(std::strtoul(argv[3], nullptr, 10));
    const auto ninst = static_cast<unsigned>(std::strtoul(argv[4], nullptr, 10));
    const auto inst = static_cast<pushseg::InstId>(std::strtoul(argv[5], nullptr, 10));
    const std::uint64_t count = argc > 6 ? std::strtoull(argv[6], nullptr, 10) : 2000;
    if (ninst == 0 || ninst > kTag) {
      std::cerr << "psmulti: 1 to 16 instances\n";
      return 2;
    }
    pushseg::Context ctx(cfg, self, "multi", inst);
    pushseg::LocalSegment inbox = ctx.create_segment(3, ninst * kWords * 8);
    inbox.publish();
    std::vector<pushseg::Connection> out;
    for (unsigned k = 0; k < ninst; ++k) {
      out.push_back(ctx.connect(peer, "multi", static_cast<pushseg::InstId>(k), 3,
                                std::chrono::seconds(60)));
    }

    std::atomic<int> bad{0};
    std::vector<std::thread> senders;
    for (unsigned k = 0; k < ninst; ++k) {
      senders.emplace_back([&, k] {
        for (std::uint64_t i = 1; i <= count; ++i) {
          const std::uint64_t v = i * kTag + inst;
          const std::uint64_t off = (inst * kWords + i % kWords) * 8;
          if (out[k].write_notify(off, &v, sizeof(v), i) != pushseg::Status::kOk) {
            std::cerr << "write_notify " << i << " to instance " << k << " failed\n";
            ++bad;
            return;
          }
        }
      });
    }
    std::vector<std::uint64_t> next(ninst, 1);
    std::uint64_t got = 0;
    const auto t0 = std::chrono::steady_clock::now();
    while (got < count * ninst && bad == 0) {
      pushseg::Event ev;
      if (inbox.wait_event(ev, std::chrono::seconds(10)) != pushseg::Status::kOk) {
        std::cerr << "no event after " << got << " notifications\n";
        ++bad;
        break;
      }
      if (ev.type != pushseg::EventType::kNotify) {
        continue;  // connect/disconnect
      }
      const unsigned k = ev.peer.inst;
      if (ev.peer.node != peer || k >= ninst) {
        std::cerr << "notification from an unexpected writer\n";
        ++bad;
        break;
      }
      const std::uint64_t v = *inbox.at<std::uint64_t>((k * kWords + ev.imm % kWords) * 8);
      const std::uint64_t i = v / kTag;
      if (ev.imm != next[k] || v % kTag != k || i % kWords != ev.imm % kWords || i < ev.imm) {
        std::cerr << "from instance " << k << ": notification " << next[k] << ", imm " << ev.imm
                  << ", word holds " << v << "\n";
        ++bad;
        break;
      }
      ++next[k];
      ++got;
    }
    for (std::thread& t : senders) {
      t.join();
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "instance " << unsigned(inst) << ": received " << got << " of " << count * ninst
              << " from " << ninst << " writers in order, " << static_cast<long>(got / s)
              << " notifications/s\n";
    return bad == 0 ? 0 : 1;
  } catch (const pushseg::Error& e) {
    std::cerr << "psmulti: " << e.what() << "\n";
    return 1;
  }
}
