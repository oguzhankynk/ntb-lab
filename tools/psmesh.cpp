// SPDX-License-Identifier: MIT
// psmesh: pushseg processes on several nodes, every one talking to every one
// on the other nodes. Instance <inst> of app "mesh" on <self> connects to all
// <ninst> instances of each node in <peers> and sends each one <count>
// write_notify(); it checks that every notification from every writer
// arrives, once and in order, with its data.
//
//   psmesh <config> <self-node> <peer,peer,...> <ninst> <inst> [count]
#include "pushseg/pushseg.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
// Writer w (node * 16 + inst) owns words [w * kWords, (w + 1) * kWords) of
// our inbox. Value for notification i: i * 256 + w, at word i % kWords of
// that range. A writer may run ahead, so a word holds value i or a later one
// of the same residue: never an older one, never another writer's.
constexpr std::uint64_t kWords = 64;
constexpr std::uint64_t kTag = 256;
constexpr unsigned kMaxNodes = 8;
constexpr unsigned kMaxInst = 16;
}  // namespace

int main(int argc, char** argv) {
  if (argc < 6) {
    std::cerr << "usage: psmesh <config> <self> <peer,peer,...> <ninst> <inst> [count]\n";
    return 2;
  }
  try {
    const pushseg::Config cfg = pushseg::Config::load(argv[1]);
    const auto self = static_cast<pushseg::NodeId>(std::strtoul(argv[2], nullptr, 10));
    std::vector<pushseg::NodeId> peers;
    {
      std::stringstream ss(argv[3]);
      std::string t;
      while (std::getline(ss, t, ',')) {
        peers.push_back(static_cast<pushseg::NodeId>(std::strtoul(t.c_str(), nullptr, 10)));
      }
    }
    const auto ninst = static_cast<unsigned>(std::strtoul(argv[4], nullptr, 10));
    const auto inst = static_cast<pushseg::InstId>(std::strtoul(argv[5], nullptr, 10));
    const std::uint64_t count = argc > 6 ? std::strtoull(argv[6], nullptr, 10) : 1000;
    if (ninst == 0 || ninst > kMaxInst || self >= kMaxNodes) {
      std::cerr << "psmesh: 1 to 16 instances, nodes below 8\n";
      return 2;
    }
    const std::uint64_t me = self * kMaxInst + inst;
    pushseg::Context ctx(cfg, self, "mesh", inst);
    pushseg::LocalSegment inbox = ctx.create_segment(4, kMaxNodes * kMaxInst * kWords * 8);
    inbox.publish();
    std::vector<pushseg::Connection> out;
    for (pushseg::NodeId p : peers) {
      for (unsigned k = 0; k < ninst; ++k) {
        out.push_back(ctx.connect(p, "mesh", static_cast<pushseg::InstId>(k), 4,
                                  std::chrono::seconds(60)));
      }
    }

    std::atomic<int> bad{0};
    std::vector<std::thread> senders;
    for (auto& c : out) {
      senders.emplace_back([&, cp = &c] {
        for (std::uint64_t i = 1; i <= count; ++i) {
          const std::uint64_t v = i * kTag + me;
          const std::uint64_t off = (me * kWords + i % kWords) * 8;
          if (cp->write_notify(off, &v, sizeof(v), i) != pushseg::Status::kOk) {
            std::cerr << "write_notify " << i << " failed\n";
            ++bad;
            return;
          }
        }
      });
    }
    std::map<std::uint64_t, std::uint64_t> next;  // writer -> next notification
    for (pushseg::NodeId p : peers) {
      for (unsigned k = 0; k < ninst; ++k) {
        next[p * kMaxInst + k] = 1;
      }
    }
    const std::uint64_t total = count * next.size();
    std::uint64_t got = 0;
    const auto t0 = std::chrono::steady_clock::now();
    while (got < total && bad == 0) {
      pushseg::Event ev;
      if (inbox.wait_event(ev, std::chrono::seconds(20)) != pushseg::Status::kOk) {
        std::cerr << "no event after " << got << " notifications\n";
        ++bad;
        break;
      }
      if (ev.type != pushseg::EventType::kNotify) {
        continue;  // connect/disconnect
      }
      const std::uint64_t w = ev.peer.node * kMaxInst + ev.peer.inst;
      const auto it = next.find(w);
      if (it == next.end()) {
        std::cerr << "notification from an unexpected writer\n";
        ++bad;
        break;
      }
      const std::uint64_t v = *inbox.at<std::uint64_t>((w * kWords + ev.imm % kWords) * 8);
      const std::uint64_t i = v / kTag;
      if (ev.imm != it->second || v % kTag != w || i % kWords != ev.imm % kWords || i < ev.imm) {
        std::cerr << "from node " << ev.peer.node << " instance " << unsigned(ev.peer.inst)
                  << ": notification " << it->second << ", imm " << ev.imm << ", word holds "
                  << v << "\n";
        ++bad;
        break;
      }
      ++it->second;
      ++got;
    }
    for (std::thread& t : senders) {
      t.join();
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "node " << self << " instance " << unsigned(inst) << ": received " << got
              << " of " << total << " from " << next.size() << " writers in order, "
              << static_cast<long>(got / s) << " notifications/s\n";
    return bad == 0 ? 0 : 1;
  } catch (const pushseg::Error& e) {
    std::cerr << "psmesh: " << e.what() << "\n";
    return 1;
  }
}
