// Input acknowledgements: inputs the peer has not confirmed receiving are
// resent for as long as it takes, so no amount of packet loss can leave both
// peers waiting for an input that is never sent again.

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cstdint>
#include <functional>
#include <map>
#include <vector>

#include "controller/rollbackController.hpp"
#include "net_game_harness.hpp"
#include "rand.hpp"
#include "worm.hpp"

namespace {

struct Packet {
  int deliver_at;
  uint8_t generation;
  uint32_t base_frame;
  std::vector<uint8_t> inputs;
  uint32_t local_frame;
  int32_t ack;
};

// Two controllers joined the way NetSession joins them: every batch also
// carries the sender's acknowledgement. Frame-advantage stalls stay on.
struct AckedPair {
  // Return true to drop a packet. `from` is the sending peer.
  using Drop = std::function<bool(int tick, int from, uint8_t generation)>;

  explicit AckedPair(bool skip_weapon_select, uint32_t input_delay)
      : pair(rollback_test::MakeRollbackPair({.lives = 1000, .health = 100})),
        peers{
            pair.a.get(),
            pair.b.get(),
        } {
    for (int p = 0; p < 2; ++p) {
      RollbackController& self = *peers[p];
      self.SetSkipWeaponSelection(skip_weapon_select);
      self.SetFrameAdvantageEnabled(/*enabled=*/true);
      self.SetInputDelay(input_delay);
      self.SetInputAcksEnabled(/*enabled=*/true);
      self.SetInputCallbacks([this, p, &self](uint8_t generation, uint32_t base_frame,
                                              uint8_t count, uint8_t const* inputs,
                                              uint32_t local_frame) {
        if (drop && drop(tick, p, generation)) {
          return;
        }
        in_flight[1 - p].push_back(
            {.deliver_at = tick + latency[p] +
                           (jitter > 0 ? static_cast<int>(jitter_rng() % (jitter + 1)) : 0),
             .generation = generation,
             .base_frame = base_frame,
             .inputs = {inputs, inputs + count},
             .local_frame = local_frame,
             .ack = self.ReceivedThrough()});
      });
      self.SetChecksumCallback([this, p](uint8_t generation, uint32_t frame, uint32_t checksum) {
        checksums[p][{generation, frame}] = checksum;
      });
      self.Focus();
      for (uint32_t f = 0; f < input_delay; ++f) {
        self.InjectRemoteInput(f, 0);
      }
    }
  }

  void Tick(uint8_t input_a, uint8_t input_b) {
    peers[0]->SetLocalControlState(input_a);
    peers[1]->SetLocalControlState(input_b);
    peers[0]->Process();
    peers[1]->Process();
    Deliver();
  }

  void Deliver() {
    for (int p = 0; p < 2; ++p) {
      std::erase_if(in_flight[p], [&](Packet const& k) {
        if (k.deliver_at > tick) {
          return false;
        }
        peers[p]->InjectRemoteBatch(k.generation, k.base_frame,
                                    static_cast<uint8_t>(k.inputs.size()), k.inputs.data(),
                                    k.local_frame);
        peers[p]->AckLocalInputs(k.generation, k.ack);
        return true;
      });
    }
    ++tick;
  }

  void RequireSameTimeline() const {
    int compared = 0;
    for (auto const& [kKey, kChecksum] : checksums[0]) {
      auto const kOther = checksums[1].find(kKey);
      if (kOther != checksums[1].end()) {
        ++compared;
        REQUIRE(kOther->second == kChecksum);
      }
    }
    REQUIRE(compared > 0);
  }

  rollback_test::RollbackPair pair;
  RollbackController* peers[2];
  Drop drop;
  int latency[2] = {1, 1};  // ticks, indexed by sender
  int jitter = 0;           // extra random delay, 0..jitter ticks
  Rand jitter_rng{1234};
  int tick = 0;
  std::vector<Packet> in_flight[2];
  std::map<std::pair<uint8_t, uint32_t>, uint32_t> checksums[2];
};

uint8_t RandomInput(Rand& rng) { return static_cast<uint8_t>(rng() & 0x7f); }

}  // namespace

TEST_CASE("Match resumes after a one-way loss burst of any length", "[rollback][acks]") {
  int const kBurst = GENERATE(7, 8, 12, 40, 300);
  auto const kDelay = static_cast<uint32_t>(GENERATE(1, 3, 7));
  CAPTURE(kBurst, kDelay);

  AckedPair net(/*skip_weapon_select=*/true, kDelay);
  net.drop = [&](int tick, int from, uint8_t) {
    return from == 0 && tick >= 200 && tick < 200 + kBurst;
  };
  Rand rng(3);
  for (int i = 0; i < 200 + kBurst + 300; ++i) {
    uint8_t const kA = RandomInput(rng);
    net.Tick(kA, RandomInput(rng));
  }

  CHECK(net.peers[0]->ConfirmedFrame() > 400);
  CHECK(net.peers[1]->ConfirmedFrame() > 400);
  net.RequireSameTimeline();
}

TEST_CASE("Match survives heavy random loss in both directions", "[rollback][acks]") {
  AckedPair net(/*skip_weapon_select=*/true, /*input_delay=*/1);
  Rand loss(99);
  net.drop = [&](int, int, uint8_t) { return loss() % 100 < 60; };
  Rand rng(3);
  for (int i = 0; i < 4000; ++i) {
    uint8_t const kA = RandomInput(rng);
    net.Tick(kA, RandomInput(rng));
  }

  CHECK(net.peers[0]->ConfirmedFrame() > 1000);
  CHECK(net.peers[1]->ConfirmedFrame() > 1000);
  net.RequireSameTimeline();
}

// The first peer to finish weapon select moves on to a new generation. The
// other one may still be missing inputs from the old generation.
TEST_CASE("Losing the last weapon select packets does not strand a peer", "[rollback][acks]") {
  int const kExtraLoss = GENERATE(0, 5, 60);
  CAPTURE(kExtraLoss);

  AckedPair net(/*skip_weapon_select=*/false, /*input_delay=*/1);
  constexpr uint8_t kDown = uint8_t{1} << Worm::kDown;
  constexpr uint8_t kFire = uint8_t{1} << Worm::kFire;
  auto script = [](int i) -> uint8_t {
    if (i < 12) {
      return i % 2 == 0 ? kDown : 0;
    }
    return i == 14 ? kFire : 0;
  };

  // Nothing from peer 0 arrives from the moment it presses Fire on DONE until
  // `kExtraLoss` ticks after it has entered the game phase.
  int entered_game_at = -1;
  net.drop = [&](int tick, int from, uint8_t) {
    if (from != 0 || tick < 14) {
      return false;
    }
    return entered_game_at < 0 || tick <= entered_game_at + kExtraLoss;
  };
  for (int i = 0; i < 600; ++i) {
    net.Tick(script(i), script(i));
    if (entered_game_at < 0 && net.peers[0]->State() == kStateGame) {
      entered_game_at = i;
    }
  }

  REQUIRE(entered_game_at >= 0);
  CHECK(net.peers[0]->ConfirmedFrame() > 200);
  CHECK(net.peers[1]->State() == kStateGame);
  CHECK(net.peers[1]->ConfirmedFrame() > 200);
  net.RequireSameTimeline();
}

// A steady connection must not cost any speed: latency alone does not mean a
// peer is ahead. Prediction covers a one-way delay of kMaxRollback + delay.
TEST_CASE("Match runs at full speed over a steady connection with latency", "[rollback][acks]") {
  struct Link {
    int a_to_b, b_to_a, jitter;
  };
  auto const kLink = GENERATE(Link{1, 1, 0}, Link{4, 4, 0}, Link{7, 7, 0}, Link{2, 7, 0},
                              Link{7, 2, 0}, Link{4, 4, 2}, Link{2, 2, 4});
  CAPTURE(kLink.a_to_b, kLink.b_to_a, kLink.jitter);

  AckedPair net(/*skip_weapon_select=*/true, /*input_delay=*/1);
  net.latency[0] = kLink.a_to_b;
  net.latency[1] = kLink.b_to_a;
  net.jitter = kLink.jitter;
  Rand rng(3);
  for (int i = 0; i < 1000; ++i) {
    uint8_t const kA = RandomInput(rng);
    net.Tick(kA, RandomInput(rng));
  }

  CHECK(net.peers[0]->CurrentFrame() >= 980);
  CHECK(net.peers[1]->CurrentFrame() >= 980);
  net.RequireSameTimeline();
}

// No two machines tick at exactly the same rate, and one may start late. The
// one in front has to wait; the one behind must never be slowed down.
TEST_CASE("The peer that is ahead waits for the other", "[rollback][acks]") {
  int const kLatency = GENERATE(1, 4, 7);
  CAPTURE(kLatency);

  AckedPair net(/*skip_weapon_select=*/true, /*input_delay=*/1);
  net.latency[0] = net.latency[1] = kLatency;
  Rand rng(3);
  int b_ticks = 0;
  for (int i = 0; i < 2000; ++i) {
    net.peers[0]->SetLocalControlState(RandomInput(rng));
    net.peers[0]->Process();
    // B starts 30 ticks late and runs 2% slower.
    if (i >= 30 && i % 50 != 0) {
      net.peers[1]->SetLocalControlState(RandomInput(rng));
      net.peers[1]->Process();
      ++b_ticks;
    }
    net.Deliver();
  }

  auto const kFrameA = static_cast<int>(net.peers[0]->CurrentFrame());
  auto const kFrameB = static_cast<int>(net.peers[1]->CurrentFrame());
  CHECK(kFrameB >= b_ticks - 10);
  CHECK(kFrameA - kFrameB <= 4);
  CHECK(kFrameA >= kFrameB);
  net.RequireSameTimeline();
}
