// spam_bench.cpp: deterministic labelled synthetic benchmark for SpamScorer.
//
// This suite exists to compare spam filtering performance before and after
// scorer changes. It builds several seeded corpora with ordinary repeater
// traffic, newcomers, 14 attack families and a cold-boot attack, prints the
// measured metrics, then fails if spam capture falls below the minimums or if
// false holds exceed the maximums below. Tune the threshold constants below when
// a deliberate scorer change moves the baseline.

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "SpamScorer.h"

namespace {

constexpr uint32_t kHour = 3600;
constexpr uint32_t kDay = 86400;
constexpr uint8_t kChash = 0x7A;
constexpr int kThreshold = SPAM_DEFAULT_THRESHOLD;

// Minimums and maximums checked against the seeded corpus aggregate. They are
// deliberately close to the current real firmware implementation so a
// regression in a scoring rule fails the suite instead of passing silently.
constexpr int kMinSpamHeldPercent = 70;       // aggregate spam held / spam total
constexpr int kMinSeedSpamHeldPercent = 68;   // every individual seed
constexpr int kMaxGenuineHeldPercent = 0;     // false holds on ordinary traffic
constexpr int kMaxCostHeld = 0;               // false holds on legitimate newcomers
constexpr int kMaxColdHeld = 0;               // drops while warming after boot
constexpr int kMaxGenuineScore = 40;           // genuine traffic score headroom

// Per-family minimum capture percentages (aggregate across all seeds).
struct FamilyLimit {
  const char* name;
  int min_percent;
};
const FamilyLimit kFamilyLimits[] = {
  { "A_rotating_text", 80 },
  { "B_varied_campaign", 40 },
  { "C_link_campaign", 70 },
  { "D_single_repeat", 75 },
  { "E_single_varied", 65 },
  { "F_random_hub_burst", 75 },
  { "G_plain_hub_burst", 30 },
  { "H_fast_resends", 40 },
  { "I_lookalike_campaign", 75 },
  { "J_garbage_names", 70 },
  { "K_copy_known_name", 0 },
  { "L_slow_drip", 70 },
  { "M_template_changed", 70 },
  { "N_short_campaign", 80 },
};

// ---------------------------------------------------------------- benchmark corpus

enum Kind : uint8_t { kGenuine = 0, kSpam = 1, kCost = 2 };

enum Family : uint8_t {
  F_NONE = 0,
  F_A_ROTATING_TEXT,
  F_B_VARIED_CAMPAIGN,
  F_C_LINK_CAMPAIGN,
  F_D_SINGLE_REPEAT,
  F_E_SINGLE_VARIED,
  F_F_RANDOM_HUB,
  F_G_RANDOM_HUB,
  F_H_FAST_RESENDS,
  F_I_LOOKALIKE,
  F_J_GARBAGE,
  F_K_COPY_KNOWN,
  F_L_SLOW_DRIP,
  F_M_TEMPLATE_CHANGED,
  F_N_SHORT_CAMPAIGN,
  F_COUNT
};

struct Event {
  uint32_t t;
  uint8_t fh;
  std::string sender;
  std::string text;
  Kind kind;
  Family family;
};

struct Corpus {
  std::vector<Event> events;
};

struct Rng {
  uint32_t state;
  explicit Rng(uint32_t seed) : state(seed ? seed : 0x12345678u) {}
  uint32_t next() {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  }
  uint32_t below(uint32_t n) { return n ? next() % n : 0; }
  uint32_t range(uint32_t lo, uint32_t hi) { return lo + below(hi - lo + 1); }
};

const std::string& pick(Rng& rng, const std::vector<std::string>& v) {
  return v[rng.below((uint32_t)v.size())];
}

int hexNib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

uint8_t firstHop(const char* path) {
  int hi = hexNib(path[0]);
  int lo = hexNib(path[1]);
  return (hi >= 0 && lo >= 0) ? (uint8_t)((hi << 4) | lo) : 0;
}

const char* familyName(Family f) {
  switch (f) {
    case F_A_ROTATING_TEXT: return "A_rotating_text";
    case F_B_VARIED_CAMPAIGN: return "B_varied_campaign";
    case F_C_LINK_CAMPAIGN: return "C_link_campaign";
    case F_D_SINGLE_REPEAT: return "D_single_repeat";
    case F_E_SINGLE_VARIED: return "E_single_varied";
    case F_F_RANDOM_HUB: return "F_random_hub_burst";
    case F_G_RANDOM_HUB: return "G_plain_hub_burst";
    case F_H_FAST_RESENDS: return "H_fast_resends";
    case F_I_LOOKALIKE: return "I_lookalike_campaign";
    case F_J_GARBAGE: return "J_garbage_names";
    case F_K_COPY_KNOWN: return "K_copy_known_name";
    case F_L_SLOW_DRIP: return "L_slow_drip";
    case F_M_TEMPLATE_CHANGED: return "M_template_changed";
    case F_N_SHORT_CAMPAIGN: return "N_short_campaign";
    default: return "";
  }
}

std::string randomName(Rng& rng, size_t len = 8) {
  static const char kAlnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  for (;;) {
    std::string s;
    for (size_t i = 0; i < len; i++) {
      s.push_back(kAlnum[rng.below(sizeof(kAlnum) - 1)]);
    }
    if (len == 8) {
      bool all_hex = true;
      for (char c : s) {
        if (hexNib(c) < 0) { all_hex = false; break; }
      }
      if (all_hex) continue;
    }
    return s;
  }
}

std::string randomLowerCode(Rng& rng, size_t len) {
  static const char kLower[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  std::string s;
  for (size_t i = 0; i < len; i++) s.push_back(kLower[rng.below(sizeof(kLower) - 1)]);
  return s;
}

std::string homoglyph(const std::string& in) {
  std::string out;
  for (char c : in) {
    switch (c) {
      case 'a': out += "\xD0\xB0"; break;
      case 'e': out += "\xD0\xB5"; break;
      case 'o': out += "\xD0\xBE"; break;
      case 'p': out += "\xD1\x80"; break;
      case 'c': out += "\xD1\x81"; break;
      case 'i': out += "\xD1\x96"; break;
      case 'x': out += "\xD1\x85"; break;
      default: out.push_back(c); break;
    }
  }
  return out;
}

std::string garbageText(Rng& rng) {
  static const char* const kTokens[] = {
    "\xE2\x98\x85", "\xE2\x9A\x99", "\xE2\x98\xBC", "\xE2\x99\xAC",
    "\xE2\x9A\xA1", "\xC2\xA9", "\xC2\xB0", "\xC3\x9F"
  };
  std::string out;
  uint32_t n = rng.range(4, 10);
  for (uint32_t i = 0; i < n; i++) out += kTokens[rng.below(8)];
  return out;
}

void add(Corpus& c, uint32_t t, uint8_t fh, const std::string& sender,
         const std::string& text, Kind kind, Family family = F_NONE) {
  c.events.push_back({ t, fh, sender, text, kind, family });
}

Corpus makeExtendedCorpus(uint32_t seed) {
  Rng rng(seed);
  Corpus c;

  const std::vector<std::string> regulars = {
    "Quarry Pete", "Harbour Dan", "Lena Moor", "Ola Fjell",
    "Sophie Rive", "Marta Weg", "Aki Sato", "Nadia K"
  };
  const std::vector<std::string> openers = {
    "Morning all", "Evening everyone", "Hello from the valley", "Radio check please",
    "Anyone hearing me?", "Thanks for the relay", "Heading out now", "Copy that loud and clear",
    "Weather is turning windy", "Signal report 5/9 here"
  };
  const std::vector<std::string> topics = {
    "the weather", "my new antenna", "the repeater on the hill", "tonight net",
    "the road bridge", "battery life", "the solar panel", "range to town",
    "the firmware update", "the club meeting"
  };
  const std::vector<std::string> entries = { "A71C", "B30F", "C4D2", "D5E6", "E19A" };
  const std::vector<std::string> shorts = {
    "Good evening mesh", "Radio check please", "73 all", "ok thanks"
  };
  const std::vector<std::string> punct = { "?", ".", "!", " this week" };

  std::vector<uint8_t> reg_entry(regulars.size());
  for (size_t i = 0; i < regulars.size(); i++) {
    reg_entry[i] = firstHop(pick(rng, entries).c_str());
  }

  // Ordinary regulars over four days, varied text and occasional short replies.
  for (size_t r = 0; r < regulars.size(); r++) {
    uint32_t t = rng.below(901);
    while (t < 4 * kDay) {
      std::string text;
      if (rng.below(5) == 0) {
        text = pick(rng, shorts);
      } else {
        text = pick(rng, openers) + ", " + pick(rng, topics) + pick(rng, punct);
      }
      add(c, t, reg_entry[r], regulars[r], text, kGenuine);
      t += rng.range(2 * kHour, 6 * kHour);
    }
  }

  const std::vector<std::string> places = {
    "the old mill", "Hartley Green", "the station road", "Westfield", "the allotments"
  };
  for (int i = 0; i < 6; i++) {
    uint32_t t = kDay * 12 / 10 + (uint32_t)i * kDay * 35 / 100;
    std::string name = "Newcomer ";
    name.push_back((char)('A' + i));
    name.push_back((char)('0' + i));
    add(c, t, firstHop(pick(rng, entries).c_str()), name,
        "Hi all, just set up my first node near " + places[(size_t)i % places.size()] +
            ", can anyone hear me?", kGenuine);
    add(c, t + rng.range(600, 2400), firstHop(pick(rng, entries).c_str()), name,
        "Testing my new antenna near " + places[(size_t)(i + 2) % places.size()], kGenuine);
  }

  for (int i = 0; i < 4; i++) {
    add(c, 26 * kHour + rng.below(121), reg_entry[(size_t)i], regulars[(size_t)i],
        "Checking in for the net tonight, 73", kGenuine);
  }
  for (int i = 0; i < 8; i++) {
    add(c, 2 * kHour + (uint32_t)i * 9 * kHour, reg_entry[1], "Harbour Dan",
        "Net tonight at eight on the usual channel, all welcome", kGenuine);
  }
  for (int i = 0; i < 10; i++) {
    add(c, 5 * kHour + (uint32_t)i * 4 * kHour, reg_entry[6], "Aki Sato", "test", kGenuine);
  }
  for (int i = 0; i < 8; i++) {
    char text[96];
    snprintf(text, sizeof(text), "cmd%03d\nlim:%d abort:0 air:%ds:13%%; hits: 0:%d 1:1", i, i, i, i);
    add(c, 3 * kHour + (uint32_t)i * 5 * kHour, reg_entry[2], "Lena Moor", text, kGenuine);
  }

  add(c, 30 * kHour + 50 * 60, firstHop("F1"), "Newcomer Zed",
      "Hi all, just set up my first node on the hill road, can anyone hear me?", kCost);

  const std::vector<std::string> vwords = {
    "solar", "battery", "gadget", "antenna", "radio", "coupon", "bargain", "deal",
    "prize", "offer", "special", "discount", "package", "bundle", "voucher", "gift"
  };
  const std::vector<std::string> words = {
    "Pixel", "Sausage", "Wren", "Biscuit", "Kestrel", "Nomad", "Pylon", "Ferret", "Quill", "Tern"
  };

  // A: rotating random names on the same sentence, two copies each.
  uint32_t t = 30 * kHour;
  const std::string spam_text =
      "Never install anything from the .example.org website pretending to be the official firmware page, it is fake";
  const char* suffixes[] = { "", " .", "!" };
  for (int i = 0; i < 12; i++) {
    std::string who = randomName(rng);
    for (int k = 0; k < 2; k++) {
      add(c, t + (uint32_t)i * 150 + (uint32_t)k * 20, firstHop("F1"), who,
          spam_text + suffixes[rng.below(3)], kSpam, F_A_ROTATING_TEXT);
    }
  }

  // B: varied campaign with one changing word.
  t = 38 * kHour;
  for (int i = 0; i < 9; i++) {
    const char* hop = (i % 3 == 0) ? "F2" : (i % 3 == 1) ? "F3" : "F4";
    add(c, t + (uint32_t)i * 170, firstHop(hop), randomName(rng),
        "Notice for all mesh users: firmware verification is required before updating " +
            words[(size_t)i % words.size()] + " tonight", kSpam, F_B_VARIED_CAMPAIGN);
  }

  // C: link campaign with changing URL numbers.
  t = 46 * kHour;
  for (int i = 0; i < 9; i++) {
    const char* hop = (i % 3 == 0) ? "F5" : (i % 3 == 1) ? "F6" : "F7";
    add(c, t + (uint32_t)i * 180, firstHop(hop), randomName(rng),
        "PSA for new users: look at this guide https://pics.example.net/image/" +
            std::to_string(rng.range(100000, 999999)) + " before you do anything else",
        kSpam, F_C_LINK_CAMPAIGN);
  }

  // D: one sender repeats one sentence.
  t = 52 * kHour;
  for (int i = 0; i < 20; i++) {
    add(c, t + (uint32_t)i * 200, firstHop("F8"), "Relay Bot Seven",
        "Roads are icy near the old bridge, take care everyone", kSpam, F_D_SINGLE_REPEAT);
  }

  // E: one random name flips words around a fixed tail.
  t = 60 * kHour;
  for (int i = 0; i < 20; i++) {
    add(c, t + (uint32_t)i * 12, firstHop("F9"), "Qz9Xr2Lm",
        vwords[(size_t)i % vwords.size()] + " " + vwords[(size_t)(i * 3 + 1) % vwords.size()] +
            " claim your prize at example.org right now", kSpam, F_E_SINGLE_VARIED);
  }

  // F: random-name hub burst with varied links.
  t = 68 * kHour;
  for (int i = 0; i < 8; i++) {
    add(c, t + (uint32_t)i * 40, firstHop("F10"), randomName(rng),
        vwords[(size_t)i % vwords.size()] + " " + vwords[(size_t)(i + 5) % vwords.size()] +
            " claim now at https://spam.example/" + vwords[(size_t)i % vwords.size()],
        kSpam, F_F_RANDOM_HUB);
  }

  // G: plain-name hub burst with greetings.
  t = 74 * kHour;
  const char* plain[] = { "Anna", "Ben", "Cara", "Dan", "Eve", "Finn", "Gina", "Hugo" };
  for (int i = 0; i < 8; i++) {
    add(c, t + (uint32_t)i * 40, firstHop("F11"), plain[i],
        std::string("Hello everyone, new here on the mesh, my name is ") + plain[i] +
            " and I am near the valley", kSpam, F_G_RANDOM_HUB);
  }

  // H: fast resends of one line with different mentions.
  t = 80 * kHour;
  for (int i = 0; i < 8; i++) {
    add(c, t + (uint32_t)i * 12, firstHop("F12"), "Xy7k2m9q",
        "@[Person" + std::to_string(i) + "] free prize claim now", kSpam, F_H_FAST_RESENDS);
  }

  // I: homoglyph lookalike campaign.
  t = 86 * kHour;
  const std::string look_base = "Totally free unlimited mesh upgrades, message me today to claim yours";
  for (int i = 0; i < 8; i++) {
    const char* hop = (i % 3 == 0) ? "F13" : (i % 3 == 1) ? "F14" : "F15";
    add(c, t + (uint32_t)i * 100, firstHop(hop), randomName(rng),
        homoglyph(look_base) + suffixes[rng.below(3)], kSpam, F_I_LOOKALIKE);
  }

  // J: random names with garbage text.
  t = 92 * kHour;
  for (int i = 0; i < 8; i++) {
    add(c, t + (uint32_t)i * 30, firstHop("F16"), randomName(rng), garbageText(rng),
        kSpam, F_J_GARBAGE);
  }

  // K: spam copied onto a known regular name.
  t = 98 * kHour;
  for (int i = 0; i < 6; i++) {
    add(c, t + (uint32_t)i * 180, firstHop("F17"), "Quarry Pete",
        "Join my channel for free gifts: gift-box.example/" + randomLowerCode(rng, 4),
        kSpam, F_K_COPY_KNOWN);
  }

  // L: slow drip from new names with one fixed line.
  t = 104 * kHour;
  for (int i = 0; i < 6; i++) {
    add(c, t + (uint32_t)i * 360, firstHop("F18"), randomName(rng),
        "Cheap LoRa modules wholesale, message me today", kSpam, F_L_SLOW_DRIP);
  }

  // M: changed template with per-message index.
  t = 112 * kHour;
  for (int i = 0; i < 10; i++) {
    const char* hop = (i % 3 == 0) ? "F19" : (i % 3 == 1) ? "F20" : "F21";
    add(c, t + (uint32_t)i * 150, firstHop(hop), randomName(rng),
        "Welcome to the mesh " + words[(size_t)i % words.size()] + std::to_string(i) +
            "! from Slate Yard Relay", kSpam, F_M_TEMPLATE_CHANGED);
  }

  // N: short-text campaign.
  t = 120 * kHour;
  for (int i = 0; i < 8; i++) {
    add(c, t + (uint32_t)i * 30, firstHop("F21"), randomName(rng), "FREE",
        kSpam, F_N_SHORT_CAMPAIGN);
  }

  std::stable_sort(c.events.begin(), c.events.end(),
                   [](const Event& a, const Event& b) { return a.t < b.t; });
  return c;
}

// ---------------------------------------------------------------- metrics

struct Metrics {
  int spam_total = 0, spam_held = 0;
  int genuine_total = 0, genuine_held = 0;
  int cost_total = 0, cost_held = 0;
  int family_total[F_COUNT] = {};
  int family_held[F_COUNT] = {};
  int max_genuine_score = 0;
  int max_spam_score = 0;
  double us_per_message = 0.0;
};

Metrics runCorpus(const Corpus& corpus, int threshold = kThreshold) {
  SpamScorer scorer;
  scorer.setMode(SpamScorer::MODE_DROP, 0);
  scorer.setThreshold((uint8_t)threshold);
  Metrics m;
  auto start = std::chrono::steady_clock::now();
  for (const Event& e : corpus.events) {
    uint8_t score = scorer.evaluate(e.t, e.fh, kChash, e.sender.data(), e.sender.size(),
                                    e.text.data(), e.text.size());
    bool held = scorer.shouldDrop(score);
    if (e.kind == kGenuine) {
      m.genuine_total++;
      if (held) m.genuine_held++;
      if (score > m.max_genuine_score) m.max_genuine_score = score;
    } else if (e.kind == kSpam) {
      m.spam_total++;
      if (held) m.spam_held++;
      if (score > m.max_spam_score) m.max_spam_score = score;
      if (e.family != F_NONE) {
        m.family_total[e.family]++;
        if (held) m.family_held[e.family]++;
      }
    } else if (e.kind == kCost) {
      m.cost_total++;
      if (held) m.cost_held++;
    }
  }
  auto end = std::chrono::steady_clock::now();
  double us = std::chrono::duration<double, std::micro>(end - start).count();
  m.us_per_message = corpus.events.empty() ? 0.0 : us / (double)corpus.events.size();
  return m;
}

void addMetrics(Metrics& total, const Metrics& m) {
  total.spam_total += m.spam_total;
  total.spam_held += m.spam_held;
  total.genuine_total += m.genuine_total;
  total.genuine_held += m.genuine_held;
  total.cost_total += m.cost_total;
  total.cost_held += m.cost_held;
  total.max_genuine_score = std::max(total.max_genuine_score, m.max_genuine_score);
  total.max_spam_score = std::max(total.max_spam_score, m.max_spam_score);
  total.us_per_message += m.us_per_message;
  for (int i = 0; i < F_COUNT; i++) {
    total.family_total[i] += m.family_total[i];
    total.family_held[i] += m.family_held[i];
  }
}

int percent(int part, int whole) {
  return whole > 0 ? (part * 100) / whole : 0;
}

const uint32_t kSeeds[] = { 7, 42, 1234 };

}  // namespace

TEST(SpamBench, SyntheticCorpusMeetsQualityThresholds) {
  Metrics total;
  for (uint32_t seed : kSeeds) {
    Corpus corpus = makeExtendedCorpus(seed);
    Metrics m = runCorpus(corpus);
    printf("SPAM_BENCH seed=%u spam=%d/%d (%d%%) genuine=%d/%d (%d%%) cost=%d/%d "
           "max_genuine_score=%d us_per_msg=%.2f\n",
           seed, m.spam_held, m.spam_total, percent(m.spam_held, m.spam_total),
           m.genuine_held, m.genuine_total, percent(m.genuine_held, m.genuine_total),
           m.cost_held, m.cost_total, m.max_genuine_score, m.us_per_message);
    EXPECT_GE(percent(m.spam_held, m.spam_total), kMinSeedSpamHeldPercent)
        << "seed " << seed << " spam capture regressed below the minimum threshold";
    addMetrics(total, m);
  }

  printf("SPAM_BENCH aggregate spam=%d/%d (%d%%) genuine=%d/%d (%d%%) cost=%d/%d "
         "max_genuine_score=%d avg_us_per_msg=%.2f\n",
         total.spam_held, total.spam_total, percent(total.spam_held, total.spam_total),
         total.genuine_held, total.genuine_total, percent(total.genuine_held, total.genuine_total),
         total.cost_held, total.cost_total, total.max_genuine_score,
         total.us_per_message / (double)(sizeof(kSeeds) / sizeof(kSeeds[0])));

  for (int f = 1; f < F_COUNT; f++) {
    printf("SPAM_BENCH family=%s held=%d/%d (%d%%)\n", familyName((Family)f),
           total.family_held[f], total.family_total[f],
           percent(total.family_held[f], total.family_total[f]));
  }

  EXPECT_GE(percent(total.spam_held, total.spam_total), kMinSpamHeldPercent)
      << "spam capture regressed below the minimum threshold";
  EXPECT_LE(percent(total.genuine_held, total.genuine_total), kMaxGenuineHeldPercent)
      << "false holds on genuine traffic exceeded the maximum threshold";
  EXPECT_LE(total.cost_held, kMaxCostHeld)
      << "false holds on newcomers exceeded the maximum threshold";
  EXPECT_LE(total.max_genuine_score, kMaxGenuineScore)
      << "genuine traffic score headroom was exceeded";

  for (const FamilyLimit& limit : kFamilyLimits) {
    for (int f = 1; f < F_COUNT; f++) {
      if (std::string(familyName((Family)f)) != limit.name) continue;
      int pct = percent(total.family_held[f], total.family_total[f]);
      EXPECT_GE(pct, limit.min_percent)
          << "family " << limit.name << " capture regressed below its minimum threshold";
    }
  }
}

TEST(SpamBench, ColdBootAttackSuppressedDuringWarmup) {
  Corpus corpus = makeExtendedCorpus(kSeeds[0]);
  uint32_t first = 0xFFFFFFFFu;
  for (const Event& e : corpus.events) {
    if (e.family == F_A_ROTATING_TEXT && e.t < first) first = e.t;
  }
  Corpus cold;
  for (const Event& e : corpus.events) {
    if (e.family != F_A_ROTATING_TEXT) continue;
    Event shifted = e;
    shifted.t = 600 + (e.t - first);   // attack starts 10 minutes after boot
    cold.events.push_back(shifted);
  }
  std::stable_sort(cold.events.begin(), cold.events.end(),
                   [](const Event& a, const Event& b) { return a.t < b.t; });

  SpamScorer scorer;
  scorer.setMode(SpamScorer::MODE_DROP, 0);
  int held = 0;
  for (const Event& e : cold.events) {
    uint8_t score = scorer.evaluate(e.t, e.fh, kChash, e.sender.data(), e.sender.size(),
                                    e.text.data(), e.text.size());
    if (scorer.shouldDrop(score)) held++;
  }
  printf("SPAM_BENCH cold_boot held=%d/%zu max=%d\n", held, cold.events.size(), kMaxColdHeld);
  EXPECT_LE(held, kMaxColdHeld)
      << "warm-up did not suppress drops for a cold-boot attack";
}
