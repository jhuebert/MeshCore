// test_packet_filter.cpp — native unit tests for the simple_repeater packet
// filter (examples/simple_repeater/PacketFilter* + PatternMatch* + TinyRegex).
// Built by [env:native_packet_filter] in platformio.ini; see that env for the
// shim and stub notes.
//
// Sections: TinyRegex, PatternMatch, packet-level matching, content rules,
// advert rate limiter, management/persistence, and the filter CLI.
//
// Coverage map (2026-09-13 host-native gap analysis; on-air semantics mirrored
// from the Phase-4 raw-packet suites):
//   hops exact/range/exclusive/unbounded/direct  -> HopsExactAndRange,
//       HopsExclusiveBounds, HopsUnboundedBelowAndAbove, HopsIgnoredForDirectTraffic
//   path anchors/chains/windows/clamping/0-hop   -> Path* tests
//   region lists + unscoped + exact-name         -> Region* tests
//   type/route/hsize/len/snr                     -> Type/Route/Hsize/Len/Snr* tests
//   content rules + keyed channels               -> content-rules section
//   limiter windows/cache/origin keys            -> advert rate limiter section
//   persistence roundtrip/upgrade/truncation     -> management/persistence section
//   CLI quoting/errors/capacity                  -> filter CLI surface section
//   throttle spacing/window/fall-through/state   -> per-rule throttle (rate
//       gate) section; throttle= parse/echo/capacity -> filter CLI surface;
//       throttle persistence + v6 record growth  -> management/persistence
//   regex budget/anchors/classes                 -> TinyRegex* tests
//   pattern alternation (split/reject/budget)    -> PatternMatch* tests
//   hook order (battery gate -> checkPacket -> disable_fwd, MyMesh.cpp
//       allowPacketForward; checkContent in onGroupDataRecv) is a MyMesh
//       wiring property, asserted by code review of the hook lines, not here

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "FilterTestHelpers.h"

// The on-disk config path and the lazy-save delay, mirroring PacketFilter.cpp.
static constexpr uint8_t CFG_VERSION = 7;
static constexpr unsigned long CFG_SAVE_DELAY_MS = 3000;
static const char* CFG_FILE = "/filter_cfg";

static std::vector<std::string> splitOnSpace(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (c == ' ') { out.push_back(cur); cur.clear(); }
    else cur += c;
  }
  out.push_back(cur);
  return out;
}



// ============================================================
// UNIT TESTS: TinyRegex (vendored tiny-regex-c + step budget)
// ============================================================

// Native tests for TinyRegex — the vendored tiny-regex-c with the fork's
// backtracking step budget and UTF-8-safe literal matching.

#include <gtest/gtest.h>

#include <cstring>
#include <string>

#include "TinyRegex.h"

static int match(const char* pattern, const char* text, int* len = nullptr) {
  int l;
  int idx = re_match(pattern, text, &l);
  if (len) *len = l;
  return idx;
}

TEST(TinyRegexLiterals, PlainMatch) {
  int len;
  EXPECT_EQ(match("hello", "say hello world", &len), 4);
  EXPECT_EQ(len, 5);
}

TEST(TinyRegexLiterals, NoMatch) {
  EXPECT_EQ(match("xyz", "say hello world"), -1);
}

TEST(TinyRegexLiterals, EmptyPatternMatchesEmptyAtStart) {
  EXPECT_EQ(match("", "abc"), 0);
}

TEST(TinyRegexAnchors, StartAnchor) {
  EXPECT_EQ(match("^hello", "hello world"), 0);
  EXPECT_EQ(match("^ello", "hello world"), -1);
}

TEST(TinyRegexAnchors, EndAnchor) {
  EXPECT_EQ(match("world$", "hello world"), 6);
  EXPECT_EQ(match("worl$", "hello world"), -1);
}

TEST(TinyRegexAnchors, BothAnchors) {
  EXPECT_EQ(match("^abc$", "abc"), 0);
  EXPECT_EQ(match("^abc$", "abcd"), -1);
}

TEST(TinyRegexClasses, Dot) {
  EXPECT_EQ(match("h.llo", "hello"), 0);
  EXPECT_EQ(match("h.llo", "hallo"), 0);
}

TEST(TinyRegexClasses, CharClass) {
  EXPECT_EQ(match("[abc]+", "xxabbay"), 2);
  EXPECT_EQ(match("[abc]+", "xxxy"), -1);
}

TEST(TinyRegexClasses, InvertedClass) {
  EXPECT_EQ(match("[^abc]+", "abxyzab"), 2);
  EXPECT_EQ(match("[^abc]+", "abcabc"), -1);
}

TEST(TinyRegexClasses, RangeClass) {
  EXPECT_EQ(match("[a-f]+", "zzabcdefzz"), 2);
  EXPECT_EQ(match("[0-9]+", "abc123"), 3);
}

TEST(TinyRegexEscapes, DigitAndWord) {
  EXPECT_EQ(match("\\d+", "ab-1234"), 3);
  EXPECT_EQ(match("\\w+", "  foo_1"), 2);
  EXPECT_EQ(match("\\W+", "ab!!?"), 2);
}

TEST(TinyRegexEscapes, Whitespace) {
  EXPECT_EQ(match("\\s+", "ab  \t c"), 2);
  EXPECT_EQ(match("\\S+", "   abc"), 3);
}

TEST(TinyRegexEscapes, Utf8LiteralBytes) {
  // fork fix: literal bytes >= 0x80 compare as unsigned char (multi-byte
  // UTF-8, e.g. emoji) — subject/pattern are raw bytes
  const char* subject = "hi \xF0\x9F\x98\x80 there";
  EXPECT_EQ(match("i \xF0\x9F\x98\x80", subject), 1);
  EXPECT_EQ(match("\xF0\x9F\x98\x80 there", subject), 3);
}

TEST(TinyRegexQuantifiers, StarPlusQuestion) {
  EXPECT_EQ(match("ab*c", "ac"), 0);
  EXPECT_EQ(match("ab+c", "abc"), 0);
  EXPECT_EQ(match("ab+c", "ac"), -1);
  EXPECT_EQ(match("ab?c", "ac"), 0);
  EXPECT_EQ(match("ab?c", "abbc"), -1);
}

TEST(TinyRegexQuantifiers, GreedyStarScans) {
  int len;
  EXPECT_EQ(match("a*x", "baaaaaxb", &len), 1);
  EXPECT_EQ(len, 6);
}

TEST(TinyRegexBudget, AbortReportsExhaustion) {
  int len;
  re_set_step_budget(10);
  // nested quantifiers over a long non-matching subject exhaust the budget
  EXPECT_EQ(re_match("a*a*a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", &len), -1);
  EXPECT_TRUE(re_budget_exhausted());

  // budget reset per call: a cheap match afterwards is fine
  EXPECT_EQ(re_match("abc", "xxabcxx", &len), 2);
  EXPECT_FALSE(re_budget_exhausted());

  re_set_step_budget(0);   // unlimited
  EXPECT_EQ(re_match("a*a*a*a*a*a*b", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", &len), -1);
  EXPECT_FALSE(re_budget_exhausted());

  re_set_step_budget(5000);   // restore the compiled-in default
}

TEST(TinyRegexBudget, CompletableMatchWithinBudget) {
  int len;
  re_set_step_budget(10);
  EXPECT_EQ(re_match("a*b", "aaab", &len), 0);
  EXPECT_FALSE(re_budget_exhausted());
  re_set_step_budget(5000);
}

TEST(TinyRegexCompile, ValidPatternsCompile) {
  EXPECT_TRUE(re_compile("^hello world$") != nullptr);
  EXPECT_TRUE(re_compile("[a-zA-Z0-9_]+") != nullptr);
}

TEST(TinyRegexCompile, TrailingBackslashRejected) {
  // regression: a trailing '\' used to fall through compile into stale static
  // state and return a wild pointer (global-buffer-overflow, found by fuzzing)
  EXPECT_TRUE(re_compile("abc\\") == nullptr);
  EXPECT_EQ(match("abc\\", "abc"), -1);
}

TEST(TinyRegexCompile, OverlongPatternRejectedNotTruncated) {
  // the engine holds MAX_REGEXP_OBJECTS (30) symbols; longer patterns must
  // fail to compile, never silently match a truncated pattern
  std::string fits(29, 'a');
  EXPECT_TRUE(re_compile(fits.c_str()) != nullptr);
  std::string too_long(30, 'a');
  EXPECT_TRUE(re_compile(too_long.c_str()) == nullptr);
  EXPECT_EQ(match(too_long.c_str(), too_long.c_str()), -1);
}

TEST(TinyRegexClasses, UnterminatedClassRejected) {
  // missing ']': the end-of-pattern sentinel check rejects the pattern at
  // compile time (no memory-unsafe class match at runtime)
  EXPECT_TRUE(re_compile("[ab") == nullptr);
  EXPECT_EQ(match("[ab", "xaZb"), -1);
}

TEST(TinyRegexClasses, EdgeClasses) {
  EXPECT_TRUE(re_compile("[]") != nullptr);   // empty class compiles...
  EXPECT_EQ(match("[]", "abc"), -1);          // ...but matches nothing
  EXPECT_EQ(match("[-a]+", "--aa"), 0);       // leading '-' is a literal
  EXPECT_EQ(match("[a-]+", "a-a"), 0);        // trailing '-' is a literal
}

TEST(TinyRegexOperands, NothingToRepeatMatchesNothing) {
  // a quantifier or anchor used as an operand has no `ch` of its own, so it
  // used to compare an uninitialised byte and match or not depending on
  // whichever pattern was compiled before. It now matches nothing, always.
  const char* pats[] = {"*Bot", "a**", "A^B", "^*", "?x", "a?*"};
  const char* subjects[] = {"Bot", "aBot9", "", "^^", "*Bot", "a"};
  for (const char* pat : pats) {
    for (const char* subj : subjects) {
      re_compile("abcdefghijklmnopqrstuvwxyz0123456789");   // dirty the shared state
      EXPECT_EQ(match(pat, subj), -1) << pat << " vs " << subj;
    }
  }
  // a quantifier on '$' has no operand to reject, so it degenerates to matching
  // the empty string — harmless and stable, which is what matters here
  EXPECT_EQ(match("$*", "Bot"), 0);
  re_compile("abcdefghijklmnopqrstuvwxyz0123456789");
  EXPECT_EQ(match("$*", "Bot"), 0);
  // ... while every well-formed pattern keeps matching what it always did
  EXPECT_EQ(match("Bot[0-9]*", "aBot9"), 1);
  EXPECT_EQ(match("^Bot$", "Bot"), 0);
  EXPECT_EQ(match("a*b*c", "xxaabbc"), 2);
  EXPECT_EQ(match("[a-c]*b", "aab"), 0);
}

// ============================================================
// UNIT TESTS: PatternMatch (top-level '|' alternation + validation)
// ============================================================

#include "PatternMatch.h"

namespace {

// reason patternValid() reports for a rejected pattern; "" when the wrapper
// defers to the engine (caller's own "bad/long ... regex" fallback)
std::string why(const char* pattern) {
  char err[PATTERN_ERR_MAX];
  bool ok = patternValid(pattern, err, sizeof(err));
  EXPECT_FALSE(ok) << pattern;   // the reason only exists for rejected patterns
  return std::string(err);
}

// true if the pattern is accepted (its wrapper reason is printed if it is not)
bool accepted(const char* pattern) {
  char err[PATTERN_ERR_MAX];
  bool ok = patternValid(pattern, err, sizeof(err));
  EXPECT_TRUE(ok) << pattern << ": " << err;
  return ok;
}

}   // namespace

TEST(PatternMatchAlternation, MatchesEitherAlternative) {
  EXPECT_TRUE(patternMatches("Alice|Bob", "Alice"));
  EXPECT_TRUE(patternMatches("Alice|Bob", "Bob"));
  EXPECT_FALSE(patternMatches("Alice|Bob", "Carol"));
}

TEST(PatternMatchAlternation, UnanchoredAlternativesMatchAnywhere) {
  // same dialect as before: unanchored means search-anywhere
  EXPECT_TRUE(patternMatches("Alice|Bob", "not-Alice"));
  EXPECT_TRUE(patternMatches("Alice|Bob", "xxBobxx"));
  EXPECT_TRUE(patternMatches("Bot|PING", "xxPINGxx"));
}

TEST(PatternMatchAlternation, AnchorsBindToTheirOwnBranch) {
  EXPECT_TRUE(patternMatches("^A$|^B$", "A"));
  EXPECT_TRUE(patternMatches("^A$|^B$", "B"));
  EXPECT_FALSE(patternMatches("^A$|^B$", "AB"));
  // POSIX semantics: "^Alice|Bob$" is "(^Alice)|(Bob$)" — not an exact match of
  // either: "AliceX" matches the first branch, "xxBob" the second
  EXPECT_TRUE(patternMatches("^Alice|Bob$", "AliceX"));
  EXPECT_TRUE(patternMatches("^Alice|Bob$", "xxBob"));
  EXPECT_FALSE(patternMatches("^Alice|Bob$", "xAlicex xxBobx"));
}

TEST(PatternMatchEscapes, EscapedPipeAndClassPipeAreLiteral) {
  EXPECT_TRUE(patternMatches("a\\|b", "a|b"));
  EXPECT_FALSE(patternMatches("a\\|b", "aXXb"));
  EXPECT_TRUE(patternMatches("[|]", "x|y"));   // pipe inside a class
  EXPECT_TRUE(patternMatches("[|]", "|"));
  EXPECT_TRUE(patternMatches("x[ab|]z", "xbz"));   // class member, not a split
  EXPECT_TRUE(patternMatches("x[ab|]z", "x|z"));
  EXPECT_FALSE(patternMatches("x[ab|]z", "xz"));
  // escaped class terminator keeps the class open, so the '|' after it is still
  // top level: "A" matching proves the split happened
  EXPECT_TRUE(patternMatches("[\\]]|A", "A"));
  EXPECT_TRUE(patternMatches("[\\]]|A", "x]"));   // first branch is the class {]}
}

TEST(PatternMatchValidation, EmptyAlternativesRejected) {
  EXPECT_EQ(why("A|"), "empty alternative");
  EXPECT_EQ(why("|A"), "empty alternative");
  EXPECT_EQ(why("A||B"), "empty alternative");
  EXPECT_EQ(why("|"), "empty alternative");
}

TEST(PatternMatchValidation, AlternativeCapEnforced) {
  EXPECT_TRUE(accepted("a|b|c|d|e|f|g|h"));   // exactly the cap
  EXPECT_EQ(why("a|b|c|d|e|f|g|h|i"), "too many alternatives (max 8)");
}

TEST(PatternMatchValidation, EngineErrorsCarryNoReason) {
  // the wrapper defers broken branch syntax to the engine; the caller's own
  // "bad/long ... regex" wording stays authoritative
  EXPECT_EQ(why("A|[a"), "");
  EXPECT_EQ(why("A|BC\\"), "");
  // branch past the engine's symbol capacity (29 max)
  std::string deep_branch(30, 'a');
  EXPECT_EQ(why(deep_branch.c_str()), "");
}

TEST(PatternMatchDeterminism, VerdictDoesNotDependOnEarlierPatterns) {
  // re_compile() reuses one static symbol array. matchone() now refuses to
  // compare the byte it never sets for BEGIN/END/quantifier symbols, so no
  // pattern's verdict can depend on what was compiled before it; this pins that
  // down through the filter's own entry point, across the whole table.
  const char* pats[] = {"*Bot", "?x", "a**", "^*", "A^B", "^Bot$", "Bot[0-9]+",
                        "^a|b$", "[^a]+", "\\d{3}", "^$", "a|", "x[ab|]y"};
  const char* primes[] = {"a*b*c*d*", "[xyz]", "^abc$", "\\w\\d", "z", "*", "?"};
  const char* subjects[] = {"", "a", "Bot", "Bot42", "a*b", "xxBotxx", "{3}"};
  for (const char* p : pats) {
    for (const char* s : subjects) {
      bool first = patternMatches(p, s);
      for (const char* prime : primes) {
        patternMatches(prime, "seed");   // dirty the shared engine state
        EXPECT_EQ(patternMatches(p, s), first) << p << " after " << prime;
      }
    }
  }
}

TEST(PatternMatchValidation, LegacyPipePatternsKeepTheirUsableBranches) {
  // A config stored by firmware that took '|' literally can hold a pattern the
  // new dialect refuses at add time ("A||B" compiled fine as literal text).
  // Matching skips the empty branch — it would match everything — and keeps the
  // branches around it.
  EXPECT_EQ(why("A||B"), "empty alternative");
  EXPECT_TRUE(patternMatches("A||B", "A"));
  EXPECT_TRUE(patternMatches("A||B", "xBx"));
  EXPECT_FALSE(patternMatches("A||B", "zz"));
  EXPECT_TRUE(patternMatches("A|", "A"));
  EXPECT_FALSE(patternMatches("A|", "zz"));
  EXPECT_TRUE(patternMatches("|A", "A"));
  EXPECT_FALSE(patternMatches("|A", "zz"));
  EXPECT_FALSE(patternMatches("", "anything"));   // empty pattern is never a wildcard
  bool aborted = true;
  patternMatches("A||B", "A", &aborted);
  EXPECT_FALSE(aborted);
}

TEST(PatternMatchValidation, OverLongPatternIsRejectedNotTruncated) {
  // longer than either rule pattern storage, so it can never come from a config;
  // the API must still refuse it instead of reading past its split buffer
  std::string over(FILTER_SENDER_PATTERN_LEN + FILTER_TEXT_PATTERN_LEN, 'a');
  EXPECT_EQ(why(over.c_str()), "");     // no wrapper reason: the caller's length check
  bool aborted = true;
  EXPECT_FALSE(patternMatches(over.c_str(), "aa", &aborted));
  EXPECT_FALSE(patternMatches(over.c_str(), over.c_str(), &aborted));
  EXPECT_FALSE(aborted);
}

TEST(PatternMatchValidation, GroupedSpellingSplitsAtThePipe) {
  // no groups: a '|' between parentheses is still top level, so "^(A|B)$" is
  // the alternatives "^(A" and "B)$" — it matches neither A nor B, and it does
  // not match the literal name "(A|B)" as a single pattern either
  EXPECT_FALSE(patternMatches("^(A|B)$", "A"));
  EXPECT_FALSE(patternMatches("^(A|B)$", "B"));
  EXPECT_TRUE(patternMatches("^(A|B)$", "(A"));      // first branch: prefix
  EXPECT_TRUE(patternMatches("^(A|B)$", "B)"));      // second branch: suffix
  EXPECT_TRUE(patternMatches("^(A|B)$", "(A|B)x"));  // first branch, open tail
  EXPECT_TRUE(patternMatches("^(A|B)$", "x(A|B)"));  // second branch, open head
  // escaped parentheses and an escaped pipe are one literal pattern again
  EXPECT_TRUE(patternMatches("\\(A\\|B\\)", "(A|B)"));
  EXPECT_FALSE(patternMatches("\\(A\\|B\\)", "A|B"));
  EXPECT_TRUE(accepted("^(A|B)$"));   // accepted, as it always was
}

TEST(PatternMatchNoAlternation, UnchangedDialectWithoutPipe) {
  EXPECT_TRUE(patternMatches("^hello world$", "hello world"));
  EXPECT_FALSE(patternMatches("^hello world$", "hello world!"));
  EXPECT_TRUE(patternMatches("Bot[0-9]+$", "Bot42"));
  EXPECT_FALSE(patternMatches("Bot[0-9]+$", "Bot"));
  EXPECT_TRUE(patternMatches("\\d+", "ab-1234"));
  EXPECT_TRUE(patternMatches("v1\\.2", "v1.2"));
  EXPECT_FALSE(patternMatches("v1\\.2", "v1x2"));
  EXPECT_TRUE(patternMatches("RX.*OK", "RX  then OK"));
  EXPECT_FALSE(patternMatches("RX.*OK", "OK then RX"));
}

TEST(PatternMatchBudget, AbortStopsEvaluationAndIsReported) {
  re_set_step_budget(10);
  bool aborted = false;
  EXPECT_FALSE(patternMatches("a*a*a*a*a*b|a*a*a*a*a*c", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", &aborted));
  EXPECT_TRUE(aborted);

  // the flag is written per call, so a cheap pattern afterwards reports its own
  // result (as the engine does per call)
  EXPECT_TRUE(patternMatches("abc|cde", "xxabcxx", &aborted));
  EXPECT_FALSE(aborted);
  re_set_step_budget(5000);   // restore the compiled-in default
}

TEST(PatternMatchBudget, BudgetIsPerAlternative) {
  // each alternative gets the full budget, so a later branch can still match
  // after an expensive earlier one that ran out of patience
  re_set_step_budget(20);
  bool aborted = true;
  EXPECT_TRUE(patternMatches("a*a*a*a*a*b|abc", "abc", &aborted));
  EXPECT_FALSE(aborted);
  re_set_step_budget(5000);
}

// ============================================================
// UNIT TESTS: packet-level rule matching (checkPacket)
// ============================================================

// Native tests for FilterRules packet-level matching (checkPacket): rule
// predicates, first-match-wins, actions, and the advert rate limiter hooks.

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// ---------------------------------------------------------------- baseline

TEST_F(FilterTest, NoRulesAllowsEverything) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, DisabledFilterAllowsEverything) {
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  ASSERT_EQ(cli(filter, "add chanhash=AA"), "OK - rule 0 added");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0, 0);
  pkt.payload[0] = 0xAA;
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, EmptyRuleMatchesEverything) {
  ASSERT_EQ(cli(filter, "add"), "OK - rule 0 added");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, DisabledRuleIgnored) {
  expectOk(filter, "add type=advert");
  ASSERT_EQ(cli(filter, "disable 0"), "OK - rule 0 disabled");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- actions

TEST_F(FilterTest, ForwardActionCountsButForwards) {
  expectOk(filter, "add type=advert action=forward");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
}

TEST_F(FilterTest, FirstMatchWins) {
  expectOk(filter, "add type=advert action=forward");
  expectOk(filter, "add type=advert action=drop");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, HitsCounterAccumulates) {
  expectOk(filter, "add type=advert");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  filter.checkPacket(&pkt, 0, nullptr);
  filter.checkPacket(&pkt, 0, nullptr);
  EXPECT_EQ(filter.getRule(0)->hits, 2u);
}

// ---------------------------------------------------------------- type=

TEST_F(FilterTest, TypePredicate) {
  expectOk(filter, "add type=advert,txt");
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  auto txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  auto dat = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_DATA);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&txt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&dat, 0, nullptr), FILTER_ACT_ALLOW);
}

// The encrypted payload types are nameable too. They are envelope-only (see
// GenericPredicatesCoverNonAdvertTypes for why the repeater sees them at all),
// so packet-level predicates decide them.
TEST_F(FilterTest, TypePredicateMatchesEncryptedPayloadTypes) {
  expectOk(filter, "add type=req,response,msg,ack,anonreq");
  EXPECT_EQ(filter.getRule(0)->type_mask,
            FILTER_TYPE_REQ | FILTER_TYPE_RESPONSE | FILTER_TYPE_TXT_MSG |
                FILTER_TYPE_ACK | FILTER_TYPE_ANON_REQ);
  auto req = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_REQ);
  auto resp = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_RESPONSE);
  auto msg = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TXT_MSG);
  auto ack = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ACK);
  auto anon = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ANON_REQ);
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&req, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&resp, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&msg, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&ack, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&anon, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 5u);
}

// ---------------------------------------------------------------- route=

TEST_F(FilterTest, RoutePredicate) {
  expectOk(filter, "add route=direct");
  auto flood = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  auto direct = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&flood, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&direct, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, TransportFloodCountsAsFlood) {
  expectOk(filter, "add route=flood");
  auto pkt = makePacket(ROUTE_TYPE_TRANSPORT_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

// The core calls allowPacketForward() for every relayed flood, plus direct
// TRACE/MULTIPART/ACK relays — so the filter sees payload types beyond
// advert/txt/data. type_mask only distinguishes advert/txt/data; every other
// type falls through to the generic predicates (hops/len/snr/...).
// Hook order in MyMesh::allowPacketForward(): battery gate -> checkPacket() ->
// disable_fwd, so with `set repeat off` packets still reach the filter and a
// DROP pre-empts the repeat check.
TEST_F(FilterTest, GenericPredicatesCoverNonAdvertTypes) {
  expectOk(filter, "add hops=[2,*]");
  auto ack = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ACK, 10, 1, 3);
  EXPECT_EQ(filter.checkPacket(&ack, 0, nullptr), FILTER_ACT_DROP);
  auto trace = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TRACE, 10, 1, 3);
  EXPECT_EQ(filter.checkPacket(&trace, 0, nullptr), FILTER_ACT_DROP);
  auto raw = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_RAW_CUSTOM, 10, 1, 3);
  EXPECT_EQ(filter.checkPacket(&raw, 0, nullptr), FILTER_ACT_DROP);

  // a type=advert rule does not hit non-advert payloads (0-hop so the hops
  // rule stays out of the way)
  expectOk(filter, "add type=advert");
  auto ack2 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ACK, 10, 1, 0);
  EXPECT_EQ(filter.checkPacket(&ack2, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

// ---------------------------------------------------------------- hops=

TEST_F(FilterTest, HopsExactAndRange) {
  expectOk(filter, "add hops=3");          // bare = exact
  expectOk(filter, "add hops=[2,4]");      // inclusive
  auto h1 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 1);
  auto h2 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  auto h3 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 3);
  auto h4 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);
  auto h5 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 5);

  EXPECT_EQ(filter.checkPacket(&h1, 0, nullptr), FILTER_ACT_ALLOW);  // no rule
  EXPECT_EQ(filter.checkPacket(&h3, 0, nullptr), FILTER_ACT_DROP);   // rule 0: exact 3
  EXPECT_EQ(filter.checkPacket(&h2, 0, nullptr), FILTER_ACT_DROP);   // rule 1: [2,4]
  EXPECT_EQ(filter.checkPacket(&h4, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&h5, 0, nullptr), FILTER_ACT_ALLOW);  // outside both
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 2u);
}

TEST_F(FilterTest, HopsExclusiveBounds) {
  expectOk(filter, "add hops=(2,4)");
  auto h2 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  auto h3 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 3);
  auto h4 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);
  EXPECT_EQ(filter.checkPacket(&h2, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&h3, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&h4, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, HopsUnboundedBelowAndAbove) {
  expectOk(filter, "add hops=[*,2]");
  expectOk(filter, "add hops=[5,*]");
  auto h1 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 1);
  auto h3 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 3);
  auto h6 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 6);
  EXPECT_EQ(filter.checkPacket(&h1, 0, nullptr), FILTER_ACT_DROP);  // [*,2]
  EXPECT_EQ(filter.checkPacket(&h3, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&h6, 0, nullptr), FILTER_ACT_DROP);  // [5,*]
}

TEST_F(FilterTest, HopsIgnoredForDirectTraffic) {
  // hop count is meaningful for flood paths only
  expectOk(filter, "add hops=[2,4]");
  auto direct = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&direct, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- len=

TEST_F(FilterTest, LenInterval) {
  expectOk(filter, "add len=[180,*]");
  auto short_pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto edge = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 180);
  // the largest payload the packet buffer can hold; there is no 200-byte
  // packet the firmware could process
  auto long_pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, MAX_PACKET_PAYLOAD);
  EXPECT_EQ(filter.checkPacket(&short_pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&edge, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&long_pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, LenBoundaries) {
  // payload_len as measured on the wire: 0..MAX_PACKET_PAYLOAD (184)
  expectOk(filter, "add len=[0,3]");
  expectOk(filter, "add len=184");
  for (uint16_t l = 0; l <= 4; l++) {
    auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, l);
    EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr),
              l <= 3 ? FILTER_ACT_DROP : FILTER_ACT_ALLOW) << "len " << l;
  }
  auto max_pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, MAX_PACKET_PAYLOAD);
  EXPECT_EQ(filter.checkPacket(&max_pkt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 4u);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

// ---------------------------------------------------------------- snr=

TEST_F(FilterTest, SnrPredicate) {
  // snr is in dB, stored in quarter-dB units: _snr=-9 -> -2.25 dB
  expectOk(filter, "add snr=-2.25");
  auto weak = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0, -9);
  auto strong = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0, 8);
  EXPECT_EQ(filter.checkPacket(&weak, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&strong, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, SnrRangeWithOpenEnds) {
  expectOk(filter, "add snr=[*,-8.5]");   // quarter-dB: -34
  auto fringe = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0, -34);
  auto edge = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0, -33);
  EXPECT_EQ(filter.checkPacket(&fringe, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&edge, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- src=

TEST_F(FilterTest, SrcPredicateMatchesApplicableTypes) {
  expectOk(filter, "add src=A7,11");
  auto req = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_REQ);
  req.payload[1] = 0xA7;
  auto resp = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_RESPONSE);
  resp.payload[1] = 0x11;
  auto txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TXT_MSG);
  txt.payload[1] = 0xA7;
  auto path = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_PATH);
  path.payload[1] = 0x11;
  auto miss = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TXT_MSG);
  miss.payload[1] = 0x22;
  EXPECT_EQ(filter.checkPacket(&req, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&resp, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&txt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&path, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&miss, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, SrcPredicateRequiresApplicableType) {
  expectOk(filter, "add src=A7");
  // ANON_REQ payload[1] is the ephemeral pub_key, not a src hash: a matching
  // byte there must not satisfy src=, and every other type without a source
  // hash byte must also leave the condition unmet
  const uint8_t other_types[] = {
    PAYLOAD_TYPE_ACK,      PAYLOAD_TYPE_ADVERT,    PAYLOAD_TYPE_GRP_TXT,
    PAYLOAD_TYPE_GRP_DATA, PAYLOAD_TYPE_ANON_REQ,  PAYLOAD_TYPE_TRACE,
    PAYLOAD_TYPE_MULTIPART, PAYLOAD_TYPE_CONTROL,  PAYLOAD_TYPE_RAW_CUSTOM,
  };
  for (uint8_t type : other_types) {
    auto pkt = makePacket(ROUTE_TYPE_FLOOD, type);
    pkt.payload[1] = 0xA7;
    EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW) << "type " << (int)type;
  }
}

TEST_F(FilterTest, SrcPredicateShortPayloadDoesNotMatch) {
  expectOk(filter, "add src=A7");
  // an applicable type too short to carry a src hash leaves the condition
  // unmet, so the rule does not match and the packet is allowed
  auto short_txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TXT_MSG, 1);
  EXPECT_EQ(filter.checkPacket(&short_txt, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- rssi=

TEST_F(FilterTest, RssiPredicateExact) {
  expectOk(filter, "add rssi=-50");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -50), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -49), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -51), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RssiRangeWithOpenEnds) {
  expectOk(filter, "add rssi=[*,-70]");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -70), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -80), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -69), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RssiGatesContentRules) {
  auto payload = makeGroupText("Alice", "hello world");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  expectOk(filter, "add text=hello rssi=[*,-70]");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr, 0, -70),
            FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr, 0, -69),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RssiSpanningZero) {
  expectOk(filter, "add rssi=(-80,0)");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -80), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, -40), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr, 0, 0), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->rssi.flags, FILTER_IV_SET);
}

TEST_F(FilterTest, RssiUsesPerPacketReceiveReading) {
  EXPECT_FALSE(filter.needsRssi());
  expectOk(filter, "add rssi=[-75,-55]");
  EXPECT_TRUE(filter.needsRssi());
  auto a = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  auto b = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  // no captured reading for either packet yet: rssi= does not match
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr), FILTER_ACT_ALLOW);
  filter.noteRxRssi(&a, -65.0f);
  filter.noteRxRssi(&b, -40.0f);
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&b, 0, nullptr), FILTER_ACT_ALLOW);
  // an explicit value overrides the captured reading
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr, 0, -40), FILTER_ACT_ALLOW);
  // clearing the receive-bracket record makes the packet unknown again
  filter.clearRxRssi(&a);
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RssiContentUsesRecordedReading) {
  auto payload = makeGroupText("Alice", "hello world");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  expectOk(filter, "add text=hello rssi=[*,-70]");
  filter.noteRxRssi(&pkt, -75.0f);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);
  filter.noteRxRssi(&pkt, -60.0f);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_ALLOW);
  filter.clearRxRssi(&pkt);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RssiRoundsRadioReading) {
  expectOk(filter, "add rssi=-71");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  filter.noteRxRssi(&pkt, -70.6f);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
  filter.noteRxRssi(&pkt, -70.4f);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, SrcRssiCliEchoAndFieldOrder) {
  expectOk(filter, "add region=TestNorth rssi=-40 src=a7");
  std::string got = cli(filter, "get 0");
  // hex is echoed uppercase; a bare value is an exact [v,v] interval
  size_t p_src = got.find(" src=A7");
  size_t p_rssi = got.find(" rssi=[-40,-40]");
  size_t p_reg = got.find(" region=TestNorth");
  ASSERT_NE(p_src, std::string::npos) << got;
  ASSERT_NE(p_rssi, std::string::npos) << got;
  ASSERT_NE(p_reg, std::string::npos) << got;
  EXPECT_LT(p_src, p_rssi);
  EXPECT_LT(p_rssi, p_reg);

  // chanhash= cannot combine with src=, so it has its own placeholder rule
  expectOk(filter, "add chanhash=AA region=TestNorth");
  std::string chan = cli(filter, "get 1");
  size_t p_chan = chan.find(" chanhash=AA");
  size_t p_reg2 = chan.find(" region=TestNorth");
  ASSERT_NE(p_chan, std::string::npos) << chan;
  ASSERT_NE(p_reg2, std::string::npos) << chan;
  EXPECT_LT(p_chan, p_reg2);

  // unset: neither token appears on the rule
  expectOk(filter, "add type=txt");
  std::string plain = cli(filter, "get 2");
  EXPECT_EQ(plain.find(" src="), std::string::npos);
  EXPECT_EQ(plain.find(" rssi="), std::string::npos);
}

TEST_F(FilterTest, SrcRepeatedReplacesEarlierList) {
  expectOk(filter, "add src=a7,11 src=22");
  const FilterRule* r = filter.getRule(0);
  ASSERT_EQ(r->src_count, 1u);
  EXPECT_EQ(r->src[0], 0x22);
  EXPECT_EQ(r->src[1], 0);   // no stale byte from the replaced list
}

// ---------------------------------------------------------------- hsize=

TEST_F(FilterTest, HashSizePredicate) {
  expectOk(filter, "add hsize=2,3");
  auto h1 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  auto h2 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 2, 2);
  // hsize=4 is artificial: Packet::setPath rejects hash_size 4 as reserved for
  // future use (Packet.cpp), so no such packet can arrive. This case only
  // exercises the matcher's arithmetic — it is not on-air coverage.
  auto h4 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 4, 2);
  EXPECT_EQ(filter.checkPacket(&h1, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&h2, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&h4, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- chanhash=

TEST_F(FilterTest, ChanHashPredicateOnGroupPayload) {
  expectOk(filter, "add chanhash=E6");
  auto txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  txt.payload[0] = 0xE6;
  auto other = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  other.payload[0] = 0x11;
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);  // never matches
  adv.payload[0] = 0xE6;
  EXPECT_EQ(filter.checkPacket(&txt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&other, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- path=

TEST_F(FilterTest, PathPrefixAnywhere) {
  // with hash size 1 the path entries are 0x10, 0x20, 0x30, ...
  expectOk(filter, "add path=20");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, PathAnchors) {
  // rule 0 (30$): matches when the last path entry is 0x30, i.e. 3 hops
  expectOk(filter, "add path=30$");
  auto three = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 3);
  auto four = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);
  EXPECT_EQ(filter.checkPacket(&three, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&four, 0, nullptr), FILTER_ACT_ALLOW);

  // rule 1 (^10): matches when the first path entry is 0x10 (any multi-hop
  // packet built by makePacket starts with 0x10)
  expectOk(filter, "add path=^10");
  auto two = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&two, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, PathChainWindowMatching) {
  // chain 20>30 must appear as adjacent entries somewhere in the path
  expectOk(filter, "add path=20>30");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);  // 10 20 30 40
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);

  filter.getRule(0)->path.pos = FILTER_PATH_FIRST;   // 20>30 must start at entry 0
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, PathLongerThanPathNoMatch) {
  // 5 entries exceeds FILTER_PATH_HASH_SLOTS (4): rejected at add time
  EXPECT_EQ(cli(filter, "add path=10>20>30>40>50"), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);

  expectOk(filter, "add path=10>20");
  auto onestep = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 1);
  EXPECT_EQ(filter.checkPacket(&onestep, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, PathPrefixLengthClampedToPacketHashSize) {
  // rule entry carries 4 bytes (8 hex chars); packet hash size is 1, so only
  // the first byte is compared
  expectOk(filter, "add path=10111213");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);  // entries 10 20
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, PathNotMatchedOnDirectTraffic) {
  // 0-hop traffic (e.g. a direct neighbour) carries no path hash chain and
  // never matches a path predicate
  expectOk(filter, "add path=10");
  auto direct = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_GRP_TXT, 10, 1, 0);
  EXPECT_EQ(filter.checkPacket(&direct, 0, nullptr), FILTER_ACT_ALLOW);
}

// A recorded path is flood relay history. A routed-direct packet carries an
// ITINERARY between two endpoints, and a TRACE path collects SNRs — neither is
// relay history, so path bytes that would match a flood chain must not match.
TEST_F(FilterTest, PathNeverMatchesRoutedDirectOrTrace) {
  expectOk(filter, "add path=10");

  auto direct = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(direct.path[0], 0x10);   // would match if route were ignored
  EXPECT_EQ(filter.checkPacket(&direct, 0, nullptr), FILTER_ACT_ALLOW);

  auto tdirect = makePacket(ROUTE_TYPE_TRANSPORT_DIRECT, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&tdirect, 0, nullptr), FILTER_ACT_ALLOW);

  auto trace = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_TRACE, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&trace, 0, nullptr), FILTER_ACT_ALLOW);

  // the flood equivalents still match — the predicate did not stop working
  auto flood = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&flood, 0, nullptr), FILTER_ACT_DROP);
  auto tflood = makePacket(ROUTE_TYPE_TRANSPORT_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&tflood, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, PathChainOutOfOrderNoMatch) {
  // 20>30 must appear as adjacent, in-order entries: 10 30 20 40 does not match
  expectOk(filter, "add path=20>30");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 4);
  pkt.path[1] = 0x30;
  pkt.path[2] = 0x20;
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, PathPrefixCompareWithHashSize2) {
  // hsz=2 packets carry 2-byte entries (10 11 / 20 21); rule entries are
  // prefix-compared with min(rule_len, packet hsz) bytes
  expectOk(filter, "add path=10");   // 1-byte prefix of entry 0
  auto hit = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 2, 2);
  EXPECT_EQ(filter.checkPacket(&hit, 0, nullptr), FILTER_ACT_DROP);

  // 2-byte compare: rule bytes 20 11 must not match entry 20 21 — a 1-byte
  // compare on the rule's first byte would falsely drop here
  expectOk(filter, "add path=2011");
  auto miss = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 2, 2);
  miss.path[0] = 0x20; miss.path[1] = 0x21;   // entries 20 21 / 30 31: no rule matches
  miss.path[2] = 0x30; miss.path[3] = 0x31;
  EXPECT_EQ(filter.checkPacket(&miss, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, PathBothAnchorsMatchWholePath) {
  // ^A$ (or ^A>B$): the window must be exactly the whole path — first entry
  // AND last entry anchored. A 1-hop path is the only match for a 1-entry rule.
  expectOk(filter, "add path=^10$");
  auto one = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 1);
  auto two = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  EXPECT_EQ(filter.checkPacket(&one, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&two, 0, nullptr), FILTER_ACT_ALLOW);

  expectOk(filter, "add path=^10>20$");
  auto exact = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 2);
  auto longer = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 3);
  EXPECT_EQ(filter.checkPacket(&exact, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&longer, 0, nullptr), FILTER_ACT_ALLOW);   // 10 20 30: prefix, not whole
}

// ---------------------------------------------------------------- region=

TEST_F(FilterTest, RegionPredicate) {
  expectOk(filter, "add region=TestNorth");
  RegionEntry north{ 1, 0, 0, "TestNorth" };
  RegionEntry south{ 2, 0, 0, "TestSouth" };
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &north), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &south), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);  // no region at all
}

TEST_F(FilterTest, RegionListAndUnscoped) {
  expectOk(filter, "add region=TestSouth,unscoped");
  RegionEntry south{ 2, 0, 0, "TestSouth" };
  RegionEntry unscoped{ 0, 0, 0, "" };   // wildcard region (id 0) = unscoped
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &south), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &unscoped), FILTER_ACT_DROP);
  RegionEntry north{ 1, 0, 0, "TestNorth" };
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &north), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RegionExactNameMatchOnly) {
  // "TestNorth" in the list must not match region "TestNorthEast"
  expectOk(filter, "add region=TestNorth");
  RegionEntry ne{ 3, 1, 0, "TestNorthEast" };
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, &ne), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RegionPredicateIgnoresTransportFloodWithoutRegion) {
  // MyMesh passes recv_pkt_region = NULL for flood packets whose transport
  // codes match no configured region: no named region predicate may fire
  // (only an explicit "unscoped" list entry matches, see RegionListAndUnscoped)
  expectOk(filter, "add region=TestNorth");
  auto pkt = makePacket(ROUTE_TYPE_TRANSPORT_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- deferral

TEST_F(FilterTest, ContentRulesAreDeferredNotDroppedAtPacketLevel) {
  expectOk(filter, "add chan=#defer");
  expectOk(filter, "add sender=^Bob");
  expectOk(filter, "add text=spam");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20, 1, 3);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
  EXPECT_EQ(filter.getRule(2)->hits, 0u);
}

// ============================================================
// UNIT TESTS: content rules (checkContent) + channel search
// ============================================================

// Native tests for FilterRules content matching (checkContent): keyed
// channel/sender/text predicates on the decrypted group payload.

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// ---------------------------------------------------------------- helpers

// add a rule via the CLI, then hand back the channel created for `name`
static FilterChannel* addChanRule(FilterRules& filter, const char* names) {
  std::string cmd = std::string("add chan=") + names;
  std::string reply = cli(filter, cmd.c_str());
  EXPECT_EQ(reply.substr(0, 3), "OK ") << reply;
  return filter.findChannel("#defer");
}

// ---------------------------------------------------------------- parseGroupText (behavioural)

TEST_F(FilterTest, SenderAndTextExtractedFromPayload) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto payload = makeGroupText("Alice", "hello world");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);   // Public (provisioned by begin())
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);
}

// A sender name may contain a colon (clients do not all enforce the node-name
// rule that forbids it), so the separator is the first ": " rather than the
// first ':' — otherwise the name is cut short and an exact-length pattern
// misses it.
TEST_F(FilterTest, SenderNameMayContainColon) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  expectOk(filter, "add sender=^........$ text=^hi$");
  const char* names[] = { "DF)EQ4X:", "XNC:Q-C/", "XE:P0AMN" };
  for (const char* name : names) {
    auto payload = makeGroupText(name, "hi");
    EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                  payload.len, nullptr),
              FILTER_ACT_DROP) << name;
  }
}

// The separator is the first ": ", so a colon-space inside the message text is
// not mistaken for the sender boundary.
TEST_F(FilterTest, TextColonSpaceDoesNotSplitSender) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  expectOk(filter, "add sender=^Alice$ text=\"^note: hi$\"");
  auto payload = makeGroupText("Alice", "note: hi");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);

  // a sender without a colon still falls back to the bare ':' separator
  filter.clearRules();
  expectOk(filter, "add sender=^Alice$ text=^hi$");
  uint8_t raw[MAX_PACKET_PAYLOAD] = {0};
  raw[4] = TXT_TYPE_PLAIN;
  memcpy(raw + 5, "Alice:hi", 8);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);
}

// A name that itself contains ": " is inherently ambiguous. The official
// client splits on the first ": " too, so "some: name: test: ..." has the
// sender "some" — pin that so it stays deliberate rather than drifting.
TEST_F(FilterTest, SenderNameWithColonSpaceSplitsAtFirstDelimiter) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  expectOk(filter, "add sender=^some$ text=\"^name: test: this is\"");
  auto payload = makeGroupText("some: name: test", "this is a test: hello");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);

  // the full intended name is not recoverable, so an anchored pattern for it
  // cannot match
  filter.clearRules();
  expectOk(filter, "add sender=\"^some: name: test$\"");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_ALLOW);
}

// `.` counts UTF-8 bytes, not displayed characters (see FILTER.md's Unicode
// note). An eight-character name with two two-byte '£' is ten bytes, so the
// eight-dot pattern cannot match it; the same pattern does match an eight-byte
// ASCII name.
TEST_F(FilterTest, SenderPatternDotCountsUtf8Bytes) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  expectOk(filter, "add chan=Public sender=^........$");
  auto ascii = makeGroupText("58D6>AF5", "hi");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, ascii.data,
                                ascii.len, nullptr),
            FILTER_ACT_DROP);

  // "P/M£<$£H" is 8 characters but 10 UTF-8 bytes
  filter.clearRules();
  expectOk(filter, "add sender=^........$");
  auto utf8 = makeGroupText("P/M\xC2\xA3<$\xC2\xA3H", "hi");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, utf8.data,
                                utf8.len, nullptr),
            FILTER_ACT_ALLOW);

  filter.clearRules();
  expectOk(filter, "add sender=^..........$");   // ten bytes
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, utf8.data,
                                utf8.len, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, SenderRegexIsUnanchoredByDefault) {
  expectOk(filter, "add sender=Spam");   // substring, case-sensitive
  auto payload = makeGroupText("theSpamBot", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, NoColonMeansAllText) {
  expectOk(filter, "add text=^BEACON");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);
  uint8_t raw[] = { 0, 0, 0, 0, TXT_TYPE_PLAIN, 'B', 'E', 'A', 'C', 'O', 'N', '!' };
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);
}

// The decrypted block is zero-padded to the packet buffer: parsing must stop at
// the first NUL, and must not manufacture an empty sender that `^$` can match.
TEST_F(FilterTest, GroupTextParsingStopsAtFirstNul) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  // "Alice: hello", then padding. A colon sitting in the padding must not split
  // a second (empty) sender out of the text.
  uint8_t raw[MAX_PACKET_PAYLOAD] = {0};
  raw[4] = TXT_TYPE_PLAIN;
  memcpy(raw + 5, "Alice: hello", 12);
  raw[40] = ':';            // well past the first NUL: this is padding
  raw[41] = 'Z';

  expectOk(filter, "add sender=^Alice$");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);

  // the text really is "hello": the padding colon was not treated as a separator
  filter.clearRules();
  expectOk(filter, "add text=^hello$");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, MissingSenderFieldIsNotAnEmptySender) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  // no colon at all: there is text but NO sender field, so `sender=^$` must not
  // match an empty sender that was never there
  expectOk(filter, "add sender=^$");
  {
    uint8_t raw[MAX_PACKET_PAYLOAD] = {0};
    raw[4] = TXT_TYPE_PLAIN;
    memcpy(raw + 5, "no sender here", 14);
    EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
              FILTER_ACT_ALLOW);
  }

  // a body that really is just ":" has an empty sender AND an empty text
  filter.clearRules();
  expectOk(filter, "add sender=^$");
  expectOk(filter, "add text=^$");
  {
    uint8_t raw[MAX_PACKET_PAYLOAD] = {0};
    raw[4] = TXT_TYPE_PLAIN;
    raw[5] = ':';
    EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
              FILTER_ACT_DROP);
  }
}

// The scratch sender buffer used to be 64 bytes: a longer name was truncated,
// and everything past 63 bytes was invisible to sender= patterns.
TEST_F(FilterTest, SenderBeyondSixtyFourBytesIsVisible) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);

  // 100 'a' then 10 'Z': the tail only exists past the old 64-byte buffer
  std::string name(100, 'a');
  name += std::string(10, 'Z');
  uint8_t raw[MAX_PACKET_PAYLOAD] = {0};
  raw[4] = TXT_TYPE_PLAIN;
  std::string body = name + ": hi";
  memcpy(raw + 5, body.c_str(), body.size());

  expectOk(filter, "add sender=ZZZZZZZZZZ$");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);

  // a start-anchored pattern spans the WHOLE name, Z tail included
  filter.clearRules();
  expectOk(filter, "add sender=^a+Z+$");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);

  // a name that is all 'a' does not satisfy the Z-anchored pattern
  filter.clearRules();
  expectOk(filter, "add sender=ZZZZZZZZZZ$");
  {
    uint8_t r2[MAX_PACKET_PAYLOAD] = {0};
    r2[4] = TXT_TYPE_PLAIN;
    std::string b2 = std::string(110, 'a') + ": hi";
    memcpy(r2 + 5, b2.c_str(), b2.size());
    EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, r2, sizeof(r2), nullptr),
              FILTER_ACT_ALLOW);
  }
}

TEST_F(FilterTest, ShortPayloadParsesToEmpty) {
  // len < 5: no sender, no text -> sender/text rules can never match
  expectOk(filter, "add sender=.*");
  expectOk(filter, "add text=.*");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto chan = channelFromStore(filter, 0);
  uint8_t raw[] = { 1, 2, 3 };
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

// ---------------------------------------------------------------- keyed channels

TEST_F(FilterTest, ChanPredicateMatchesDeliveredChannelSecret) {
  addChanRule(filter, "#defer");
  int pub_idx = 0, defer_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#defer") == 0) defer_idx = i;
  }
  ASSERT_GE(defer_idx, 0);

  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto matched = channelFromStore(filter, defer_idx);
  auto other = channelFromStore(filter, pub_idx);   // Public

  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, matched, nullptr, 0, nullptr),
            FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, other, nullptr, 0, nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, ChanListNamesEveryStoredChannel) {
  // A rule can name every channel the store holds: the list's length is the
  // command's length, not a cap of its own (the old 80-char buffer could only
  // fit a handful of names).
  std::string names;
  std::vector<std::string> added;
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    char name[16];
    snprintf(name, sizeof(name), "#c%02d", i);
    ASSERT_EQ(cli(filter, (std::string("chan add ") + name).c_str()).substr(0, 3), "OK ");
    if (!names.empty()) names += ",";
    names += name;
    added.push_back(name);
  }
  ASSERT_GT(names.size(), (size_t)80);
  EXPECT_EQ(cli(filter, ("add chan=" + names).c_str()), "OK - rule 0 added");
  // the rule references all of them
  uint32_t expected = 0;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    for (const std::string& name : added) {
      if (name == filter.getChannel(i)->name) expected |= (1u << i);
    }
  }
  EXPECT_EQ(filter.getRule(0)->chan_mask, expected);
  EXPECT_EQ(__builtin_popcount(expected), (int)added.size());
}

TEST_F(FilterTest, ChanListRejectsEmptyAndUnknownNames) {
  EXPECT_EQ(cli(filter, "add chan=#a,,#b"), "Err - name");
  EXPECT_EQ(cli(filter, "add chan=#a,"), "Err - name");
  EXPECT_EQ(cli(filter, "add chan=#"), "Err - name");
  EXPECT_EQ(cli(filter, "add chan=nosuchchan"), "Err - not found");
  // a name longer than the store's name storage cannot be in the store
  std::string longname = "#" + std::string(20, 'y');
  EXPECT_EQ(cli(filter, ("add chan=" + longname).c_str()),
            "Err - not found");
}

TEST_F(FilterTest, ChanPredicateMultiChannel) {
  addChanRule(filter, "#a,#b");
  int a_idx = -1, b_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#a") == 0) a_idx = i;
    if (strcmp(filter.getChannel(i)->name, "#b") == 0) b_idx = i;
  }
  ASSERT_GE(a_idx, 0);
  ASSERT_GE(b_idx, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, b_idx),
                                nullptr, 0, nullptr),
            FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, a_idx),
                                nullptr, 0, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, ContentRuleAlsoRequiresPacketPredicates) {
  // a content rule whose packet-level predicates don't match is skipped
  expectOk(filter, "add chan=#defer hops=[5,9]");
  int defer_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#defer") == 0) defer_idx = i;
  }
  ASSERT_GE(defer_idx, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20, 1, 2);   // only 2 hops
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, defer_idx),
                                nullptr, 0, nullptr),
            FILTER_ACT_ALLOW);
}

// ---------------------------------------------------------------- data payloads

TEST_F(FilterTest, GrpDataSkipsSenderTextButHonoursChan) {
  expectOk(filter, "add chan=#defer");
  expectOk(filter, "add sender=^Alice$");   // not applicable to data
  int defer_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#defer") == 0) defer_idx = i;
  }
  ASSERT_GE(defer_idx, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_DATA, 20);
  uint8_t raw[] = { 0, 0, 0, 0, TXT_TYPE_PLAIN, 'x' };   // not even parsed for data

  // chan rule applies to data
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_DATA,
                                channelFromStore(filter, defer_idx), raw, sizeof(raw), nullptr),
            FILTER_ACT_DROP);
  // sender rule cannot match (no parseable sender on data)
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_DATA, channelFromStore(filter, 0),
                                raw, sizeof(raw), nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, NonGroupPayloadTypesBypassContentRules) {
  expectOk(filter, "add sender=^Alice$");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TXT_MSG, 20);
  auto chan = channelFromStore(filter, 0);
  uint8_t raw[] = { 0 };
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_TXT_MSG, chan, raw, sizeof(raw), nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, ContentFirstMatchWinsAndForwardCounts) {
  expectOk(filter, "add sender=^Alice action=forward");
  expectOk(filter, "add sender=^Alice action=drop");
  auto payload = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, CombinedChanAndSenderMustBothMatch) {
  expectOk(filter, "add chan=#defer sender=^Alice$");
  int defer_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#defer") == 0) defer_idx = i;
  }
  ASSERT_GE(defer_idx, 0);
  auto chan = channelFromStore(filter, defer_idx);

  auto from_alice = makeGroupText("Alice", "hi");
  auto pkt1 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, from_alice.len);
  EXPECT_EQ(filter.checkContent(&pkt1, PAYLOAD_TYPE_GRP_TXT, chan, from_alice.data,
                                from_alice.len, nullptr),
            FILTER_ACT_DROP);

  auto from_bob = makeGroupText("Bob", "hi");
  auto pkt2 = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, from_bob.len);
  EXPECT_EQ(filter.checkContent(&pkt2, PAYLOAD_TYPE_GRP_TXT, chan, from_bob.data,
                                from_bob.len, nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RegexBudgetAbortFailsOpenAndCounts) {
  expectOk(filter, "add text=a*a*a*a*a*a*b");
  re_set_step_budget(10);
  auto payload = makeGroupText("S", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_ALLOW);   // fail-open: forwarded, not dropped
  EXPECT_EQ(filter.getBudgetAborts(), 1u);
  re_set_step_budget(5000);   // restore the compiled-in default
}

TEST_F(FilterTest, AlternationSenderAndText) {
  expectOk(filter, "add sender=^Alice$|^Bob$ text=^PING$|^PONG$ action=drop");
  auto chan = channelFromStore(filter, 0);

  struct { const char* sender; const char* text; uint8_t want; } cases[] = {
    { "Alice", "PING", FILTER_ACT_DROP },
    { "Bob", "PONG", FILTER_ACT_DROP },
    { "Carol", "PING", FILTER_ACT_ALLOW },   // no sender alternative matches
    { "Alice", "HELLO", FILTER_ACT_ALLOW },  // no text alternative matches
  };
  for (auto& c : cases) {
    auto payload = makeGroupText(c.sender, c.text);
    auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
    EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                  payload.len, nullptr),
              c.want)
        << c.sender << ": " << c.text;
  }
  EXPECT_EQ(filter.getRule(0)->hits, 2u);   // only the two matching pairs
}

TEST_F(FilterTest, AlternationFirstMatchWinsAgainstOverlappingRule) {
  expectOk(filter, "add text=^PING$|^PONG$");
  expectOk(filter, "add text=PING");
  auto chan = channelFromStore(filter, 0);
  auto payload = makeGroupText("S", "PING");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, AlternationBudgetAbortFailsOpenAndCountsOnce) {
  expectOk(filter, "add text=a*a*a*a*a*b|^PING$");   // first branch burns the budget
  re_set_step_budget(10);
  auto payload = makeGroupText("S", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_ALLOW);   // fail-open: forwarded, not dropped
  EXPECT_EQ(filter.getBudgetAborts(), 1u);   // one abort, not one per alternative
  re_set_step_budget(5000);   // restore the compiled-in default
}

// ---------------------------------------------------------------- searchChannelsByHash

TEST_F(FilterTest, SearchChannelsByHash) {
  expectOk(filter, "chan add #zpx");
  auto ch = filter.findChannel("#zpx");
  ASSERT_NE(ch, nullptr);
  mesh::GroupChannel dest[4];

  uint8_t hit[1] = { ch->hash };
  EXPECT_EQ(filter.searchChannelsByHash(hit, dest, 4), 1);
  EXPECT_EQ(dest[0].hash[0], ch->hash);
  EXPECT_EQ(memcmp(dest[0].secret, ch->secret, sizeof(dest[0].secret)), 0);

  uint8_t miss[1] = { (uint8_t)(ch->hash ^ 0xFF) };
  EXPECT_EQ(filter.searchChannelsByHash(miss, dest, 4), 0);
}

TEST_F(FilterTest, SearchChannelsByHashDisabledWhenFilterOff) {
  expectOk(filter, "chan add #zpx");
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  auto ch = filter.findChannel("#zpx");
  ASSERT_NE(ch, nullptr);
  mesh::GroupChannel dest[4];
  uint8_t hit[1] = { ch->hash };
  EXPECT_EQ(filter.searchChannelsByHash(hit, dest, 4), 0);
}

// ============================================================
// UNIT TESTS: per-origin advert rate limiter
// ============================================================

// Native tests for the per-origin advert rate limiter (time-bucketed Bloom
// filter, window rotation, wrap-safe timing).

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// Emulate MyMesh::allowPacketForward(): the filter check, and — only when the
// packet survives it — the commit at the successful end of the forwarding hook.
// Checking alone no longer starts an advert's rate-limit window, so a limiter
// test that only calls checkPacket() is not exercising the real path.
static uint8_t forwardPacket(FilterRules& filter, const mesh::Packet& pkt, uint32_t now_millis,
                             const RegionEntry* region = nullptr, uint32_t est_air_ms = 0) {
  g_mock_millis = now_millis;
  uint8_t action = filter.checkPacket(&pkt, now_millis, region, est_air_ms);
  if (action != FILTER_ACT_DROP) filter.onForwardAllowed(&pkt, now_millis);
  return action;
}

// A distinct flood advert origin for index `i`: makeAdvert writes four of the
// public-key bytes the limiter hashes.
static mesh::Packet makeOriginAdvert(uint32_t i) {
  uint8_t key[4] = { (uint8_t)i, (uint8_t)(i >> 8), (uint8_t)(i >> 16), 0x5A };
  return makeAdvert(key);
}

TEST_F(FilterTest, FirstAdvertRecordedRepeatDropped) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
  auto pkt = makeAdvert(key);

  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);

  // repeat flood advert within the 48h window (transport codes set to make a
  // distinct packet, same origin key)
  pkt.transport_codes[0] = 0x4242;
  EXPECT_EQ(forwardPacket(filter, pkt, 5000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);   // repeat not re-recorded
}

TEST_F(FilterTest, RepeatedCommitDoesNotDoubleCount) {
  // The core's seen table is a bounded ring, so the same advert can reach the
  // forwarding hook more than once. The commit path re-tests the filter and
  // must not count the origin again, even after the clock crosses a slice.
  filter.setAdvertRatelimit(48);
  auto pkt = makeOriginAdvert(0);
  g_mock_millis = 1000;
  filter.onForwardAllowed(&pkt, 1000);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  g_mock_millis = 412UL * 60000 + 1000;   // one slice later, still in the window
  filter.onForwardAllowed(&pkt, g_mock_millis);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
}

TEST_F(FilterTest, DistinctOriginsTrackedIndependently) {
  filter.setAdvertRatelimit(48);
  uint8_t k1[4] = { 1, 2, 3, 4 };
  uint8_t k2[4] = { 5, 6, 7, 8 };
  auto a1 = makeAdvert(k1);
  auto a2 = makeAdvert(k2)  ;
  EXPECT_EQ(forwardPacket(filter, a1, 1000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(forwardPacket(filter, a2, 1100, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 2);

  auto a1b = makeAdvert(k1);
  EXPECT_EQ(forwardPacket(filter, a1b, 2000, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, WindowExpiryAllowsAndRefreshes) {
  filter.setAdvertRatelimit(1);   // 1h window: 7 slices of 9 min => 63..72 min
  uint8_t key[4] = { 9, 9, 9, 9 };
  auto pkt = makeAdvert(key);

  uint32_t t0 = 1000;
  EXPECT_EQ(forwardPacket(filter, pkt, t0, nullptr), FILTER_ACT_ALLOW);
  // the window is quantized to whole slices, so it is never shorter than the
  // configured hour: 59 min in is still inside
  EXPECT_EQ(forwardPacket(filter, pkt, t0 + 59UL * 60000, nullptr), FILTER_ACT_DROP);
  // 61 min in can still be inside the longest (72 min) slice round
  EXPECT_EQ(forwardPacket(filter, pkt, t0 + 61UL * 60000, nullptr), FILTER_ACT_DROP);
  // past the longest boundary the advert is allowed again...
  EXPECT_EQ(forwardPacket(filter, pkt, t0 + 73UL * 60000, nullptr), FILTER_ACT_ALLOW);
  // ...and the window restarts from that moment
  EXPECT_EQ(forwardPacket(filter, pkt, t0 + 73UL * 60000 + 500, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, TimingIsWrapSafe) {
  filter.setAdvertRatelimit(1);
  uint8_t key[4] = { 0xAA, 0xBB, 0xCC, 0xDD };
  auto pkt = makeAdvert(key);

  uint32_t t0 = 0xFFFFFFF0u;   // just before the 32-bit millis() wrap
  EXPECT_EQ(forwardPacket(filter, pkt, t0, nullptr), FILTER_ACT_ALLOW);
  // now has wrapped past 0 to ~16s: still inside the 1h window
  EXPECT_EQ(forwardPacket(filter, pkt, 16000, nullptr), FILTER_ACT_DROP);
  // wrapped and past the longest window (72 min): allowed, entry refreshed
  EXPECT_EQ(forwardPacket(filter, pkt, t0 + 73UL * 60000, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, BloomTracksManyOriginsWithoutEviction) {
  filter.setAdvertRatelimit(48);
  const int N = 1600;
  // Spread first sightings across the window so they land in every time
  // bucket: 1,600 origins in a single bucket would saturate it by design.
  const uint32_t span_ms = 47UL * 3600UL * 1000UL;

  std::vector<int> admitted;
  for (int i = 0; i < N; i++) {
    uint32_t t = (uint32_t)((uint64_t)span_ms * (uint32_t)i / (uint32_t)N);
    if (forwardPacket(filter, makeOriginAdvert((uint32_t)i), t) != FILTER_ACT_DROP) {
      admitted.push_back(i);
    }
  }
  // Allow rare first-sighting false positives, but count every real admission.
  ASSERT_GE(admitted.size(), N - 20);
  EXPECT_EQ(filter.getAdvertCacheCount(), (int)admitted.size());

  for (int i : admitted) {
    auto pkt = makeOriginAdvert((uint32_t)i);
    pkt.transport_codes[0] = 0x7E;
    EXPECT_EQ(forwardPacket(filter, pkt, span_ms), FILTER_ACT_DROP) << i;
  }
  // Every drop is either a first-sighting false positive or a repeated origin.
  EXPECT_EQ(filter.getLimiterDrops(), (uint32_t)N);
}

TEST_F(FilterTest, WindowEdgeIsNeverShorterThanTheLimit) {
  filter.setAdvertRatelimit(48);
  const uint32_t slice_ms = 412UL * 60000;
  const uint32_t limit_ms = 48UL * 3600000;
  const uint32_t phases_ms[] = { 0, slice_ms / 2, slice_ms - 1 };
  for (uint32_t phase_ms : phases_ms) {
    // Reset between phases so independent timelines never rewind the clock.
    filter.clearAdvertCache();
    const uint32_t t0 = g_mock_millis + (slice_ms - g_mock_millis % slice_ms);
    auto pkt = makeOriginAdvert(0);
    ASSERT_EQ(forwardPacket(filter, pkt, t0 + phase_ms), FILTER_ACT_ALLOW);
    pkt.transport_codes[0] = 0x77;
    EXPECT_EQ(forwardPacket(filter, pkt, t0 + phase_ms + limit_ms - 1),
              FILTER_ACT_DROP) << phase_ms;
    EXPECT_EQ(forwardPacket(filter, pkt, t0 + 8 * slice_ms - 1), FILTER_ACT_DROP) << phase_ms;
    EXPECT_EQ(forwardPacket(filter, pkt, t0 + 8 * slice_ms), FILTER_ACT_ALLOW) << phase_ms;
  }
}

TEST_F(FilterTest, WindowExpiresAfterTheLongestSliceRound) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x42, 0x42, 0x42, 0x42 };
  auto pkt = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt, 0), FILTER_ACT_ALLOW);

  // 8 buckets of ceil(2880 / 7) = 412 min: the longest possible expiry is
  // 54 h 56 m. One minute later the origin is allowed again and re-recorded.
  const uint32_t longest_ms = 8UL * 412UL * 60000UL;
  pkt.transport_codes[0] = 1;
  EXPECT_EQ(forwardPacket(filter, pkt, longest_ms + 60000), FILTER_ACT_ALLOW);
  pkt.transport_codes[0] = 2;
  EXPECT_EQ(forwardPacket(filter, pkt, longest_ms + 60000), FILTER_ACT_DROP);
}

TEST_F(FilterTest, DefaultCadenceSuppressedEveryOtherAdvert) {
  // The default firmware advert cadence is 47 h. With a 48 h limit the second
  // advert inside the window is held, and the one after the window passes is
  // relayed again: suppressing rather than allowing extra is the intent.
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x47, 0x47, 0x47, 0x47 };
  bool expect_drop = false;
  for (int n = 0; n < 8; n++) {
    auto pkt = makeAdvert(key);
    pkt.transport_codes[0] = (uint8_t)n;
    uint32_t t = (uint32_t)n * 47UL * 3600UL * 1000UL;
    EXPECT_EQ(forwardPacket(filter, pkt, t), expect_drop ? FILTER_ACT_DROP : FILTER_ACT_ALLOW)
        << n;
    expect_drop = !expect_drop;
  }
}

TEST_F(FilterTest, FullKeyIdentityBeatsTheOldFourByteSample) {
  filter.setAdvertRatelimit(48);
  uint8_t sample[4] = { 0x81, 0x82, 0x83, 0x84 };
  auto a = makeAdvert(sample);
  auto b = makeAdvert(sample);
  a.payload[0] = 0xA1; a.payload[5] = 0xB1; a.payload[31] = 0xC1;   // outside the old sampled bytes
  b.payload[0] = 0xD2; b.payload[5] = 0xE2; b.payload[31] = 0xF2;

  EXPECT_EQ(forwardPacket(filter, a, 1000), FILTER_ACT_ALLOW);
  EXPECT_EQ(forwardPacket(filter, b, 1000), FILTER_ACT_ALLOW);   // independent origins
  EXPECT_EQ(filter.getAdvertCacheCount(), 2);

  auto a2 = a; a2.transport_codes[0] = 1;
  auto b2 = b; b2.transport_codes[0] = 2;
  EXPECT_EQ(forwardPacket(filter, a2, 2000), FILTER_ACT_DROP);
  EXPECT_EQ(forwardPacket(filter, b2, 2000), FILTER_ACT_DROP);
}

TEST_F(FilterTest, LongJumpClearsTheWholeWindow) {
  filter.setAdvertRatelimit(48);
  auto pkt = makeOriginAdvert(0);
  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  // A week later every bucket has been retired: the origin is new again and
  // the live count starts over instead of growing stale entries.
  const uint32_t week_ms = 7UL * 24UL * 3600UL * 1000UL;
  pkt.transport_codes[0] = 1;
  EXPECT_EQ(forwardPacket(filter, pkt, week_ms), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);
}

TEST_F(FilterTest, ChangingTheWindowClearsHistory) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x91, 0x92, 0x93, 0x94 };
  auto pkt = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  filter.setAdvertRatelimit(48);   // same window: the history is kept
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  filter.setAdvertRatelimit(24);   // the slice length changes: old buckets are meaningless
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);
  pkt.transport_codes[0] = 1;
  EXPECT_EQ(forwardPacket(filter, pkt, 2000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
}

TEST_F(FilterTest, LiveCountFollowsBucketRotation) {
  filter.setAdvertRatelimit(48);
  const uint32_t slice_ms = 412UL * 60000;   // ceil(2880 / 7) minutes

  EXPECT_EQ(forwardPacket(filter, makeOriginAdvert(0), 0), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  // Three slices later the first bucket is still inside the window.
  EXPECT_EQ(forwardPacket(filter, makeOriginAdvert(1), 3 * slice_ms), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 2);

  // A full ring (eight slices) after the first insert, its bucket has been
  // retired; the newer origins and the one admitted now remain, so the count
  // is 2, not 3.
  EXPECT_EQ(forwardPacket(filter, makeOriginAdvert(2), 8 * slice_ms + 60000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 2);

  // The bucket holding origin 1 retires three slices later.
  EXPECT_EQ(forwardPacket(filter, makeOriginAdvert(3), 11 * slice_ms + 60000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 2);
}

TEST_F(FilterTest, RatelimitStatusExpiresAdmissionsWithoutNewAdverts) {
  filter.setAdvertRatelimit(1);
  const uint32_t slice_ms = 9UL * 60000;
  ASSERT_EQ(forwardPacket(filter, makeOriginAdvert(0), 0), FILTER_ACT_ALLOW);
  ASSERT_EQ(forwardPacket(filter, makeOriginAdvert(1), slice_ms), FILTER_ACT_ALLOW);
  EXPECT_EQ(cli(filter, "ratelimit"), "ratelimit advert 1h; cache 2");

  // Even with no packets or loop calls, both status commands use the clock.
  g_mock_millis = 8 * slice_ms;
  EXPECT_EQ(cli(filter, ""),
            "on; rules 0/32; chans 1/32; ratelimit advert 1h; cache 1; limiter 0; aborted 0");
  g_mock_millis = 9 * slice_ms;
  EXPECT_EQ(cli(filter, "ratelimit"), "ratelimit advert 1h; cache 0");
}

TEST_F(FilterTest, ClearEmptiesCacheButNotCounters) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 7, 7, 7, 7 };
  auto pkt = makeAdvert(key);
  forwardPacket(filter, pkt, 1000, nullptr);
  pkt.transport_codes[0] = 1;
  forwardPacket(filter, pkt, 2000, nullptr);
  ASSERT_GT(filter.getLimiterDrops(), 0u);

  filter.clearAdvertCache();
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);
  EXPECT_GT(filter.getLimiterDrops(), 0u);   // counters are sticky until reset

  // cleared cache: the origin is recorded again instead of dropped
  auto pkt2 = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt2, 3000, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, RatelimitClearCliClearsCacheNotCounters) {
  // `ratelimit clear` clears the RAM origin cache (reboot does too) but never
  // the sticky drop/abort counters (only `filter stats` reset does)
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 7, 7, 7, 7 };
  auto pkt = makeAdvert(key);
  forwardPacket(filter, pkt, 1000, nullptr);
  pkt.transport_codes[0] = 1;
  forwardPacket(filter, pkt, 2000, nullptr);
  ASSERT_EQ(filter.getLimiterDrops(), 1u);

  ASSERT_EQ(cli(filter, "ratelimit clear"), "OK - advert cache cleared");
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);   // sticky
}

TEST_F(FilterTest, RatelimitZeroIsOff) {
  uint8_t key[4] = { 3, 1, 4, 1 };
  auto pkt = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt, 1000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);   // nothing recorded while off
  pkt.transport_codes[0] = 2;
  EXPECT_EQ(forwardPacket(filter, pkt, 2000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);      // and nothing suppressed
}

TEST_F(FilterTest, OnlyFloodAdvertsAreLimited) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x11, 0x22, 0x33, 0x44 };
  auto direct_adv = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_ADVERT, 64, 1, 0);
  for (int i = 0; i < 4; i++) direct_adv.payload[ADV_KEY_OFFSETS[i]] = key[i];
  EXPECT_EQ(forwardPacket(filter, direct_adv, 1000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);   // direct adverts not recorded

  auto flood_txt = makeAdvert(key);
  flood_txt.header = (ROUTE_TYPE_FLOOD & PH_ROUTE_MASK) | (PAYLOAD_TYPE_GRP_TXT << PH_TYPE_SHIFT);
  EXPECT_EQ(forwardPacket(filter, flood_txt, 1100, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);   // non-advert types not recorded
}

TEST_F(FilterTest, ForwardAdvertStillHitsLimiter) {
  // the limiter runs even when a forward rule matched (only a DROP pre-empts)
  expectOk(filter, "add type=advert action=forward");
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x0A, 0x0B, 0x0C, 0x0D };
  auto pkt = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt, 1000, nullptr), FILTER_ACT_FORWARD);
  pkt.transport_codes[0] = 5;
  EXPECT_EQ(forwardPacket(filter, pkt, 2000, nullptr), FILTER_ACT_DROP);   // limiter wins
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
}

// ============================================================
// UNIT TESTS: rule/channel management + persistence
// ============================================================

// Native tests for FilterRules rule/channel management and persistence
// (binary /filter_cfg format, version upgrades, lazy save).

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// The limiter's window means "relayed", not "received": a packet refused by the
// stock forwarding checks after checkPacket() must not spend the origin's budget.

TEST_F(FilterTest, RefusedAdvertDoesNotSpendTheOriginBudget) {
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x5A, 0x5B, 0x5C, 0x5D };
  auto pkt = makeAdvert(key);

  // checkPacket() passes, but the stock checks then refuse it (manual off, hop
  // limit, unknown region, loop detect) so onForwardAllowed() never runs
  EXPECT_EQ(filter.checkPacket(&pkt, 1000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);   // nothing recorded

  // the same origin must still be relayable later
  pkt.transport_codes[0] = 1;
  EXPECT_EQ(filter.checkPacket(&pkt, 2000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);

  // only once it is actually admitted does the window start
  pkt.transport_codes[0] = 2;
  EXPECT_EQ(forwardPacket(filter, pkt, 3000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
  pkt.transport_codes[0] = 3;
  EXPECT_EQ(forwardPacket(filter, pkt, 4000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
}

TEST_F(FilterTest, RuleDropNeverCommitsAnAdvertWindow) {
  filter.setAdvertRatelimit(48);
  ASSERT_EQ(cli(filter, "add type=advert action=drop"), "OK - rule 0 added");
  uint8_t key[4] = { 0x6A, 0x6B, 0x6C, 0x6D };
  auto pkt = makeAdvert(key);

  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);   // a rule drop is not a forward
  EXPECT_EQ(filter.getLimiterDrops(), 0u);
}

TEST_F(FilterTest, ForwardVerdictStillCommitsTheWindow) {
  // action=forward is terminal for the rule list but the packet IS relayed, so
  // the origin's window must start
  filter.setAdvertRatelimit(48);
  ASSERT_EQ(cli(filter, "add type=advert action=forward"), "OK - rule 0 added");
  uint8_t key[4] = { 0x7A, 0x7B, 0x7C, 0x7D };
  auto pkt = makeAdvert(key);

  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
  pkt.transport_codes[0] = 9;
  EXPECT_EQ(forwardPacket(filter, pkt, 2000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
}

TEST_F(FilterTest, AdvertLimiterRunsWhileRulesOff) {
  // The limiter follows its own window, not the rules switch: with the rules
  // off it still admits, remembers and suppresses repeats.
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x8A, 0x8B, 0x8C, 0x8D };
  auto pkt = makeAdvert(key);
  filter.setEnabled(false);
  g_mock_millis = 1000;
  EXPECT_EQ(filter.checkPacket(&pkt, 1000, nullptr), FILTER_ACT_ALLOW);
  filter.onForwardAllowed(&pkt, 1000);
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);
  pkt.transport_codes[0] = 9;
  EXPECT_EQ(filter.checkPacket(&pkt, 2000, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
}

TEST_F(FilterTest, CheckAloneRepeatedlyNeverSpendsTheBudget) {
  // the exact bug: without a commit, every check passed and nothing was ever
  // suppressed, so the limiter looked like it did nothing
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x9A, 0x9B, 0x9C, 0x9D };
  for (int i = 0; i < 5; i++) {
    auto pkt = makeAdvert(key);
    pkt.transport_codes[0] = (uint8_t)i;
    EXPECT_EQ(filter.checkPacket(&pkt, 1000, nullptr), FILTER_ACT_ALLOW);
  }
  EXPECT_EQ(filter.getLimiterDrops(), 0u);
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);
}

// A command the CLI does not understand, or a typo'd tail, must never look like
// it worked. Silently ignoring the tail turns a mistake into a success reply.
TEST_F(FilterTest, ExtraTokensAreRejectedBeforeAnythingChanges) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");   // so index checks pass
  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  struct Case { const char* cmd; const char* usage; };
  const Case cases[] = {
    { "on junk",          "Err - usage" },
    { "off junk",         "Err - usage" },
    { "list junk",        "Err - usage" },
    { "clear junk",       "Err - usage" },
    { "get 0 junk",       "Err - usage" },
    { "enable 0 junk",    "Err - usage" },
    { "del 0 junk",       "Err - usage" },
    { "move 0 1 junk",    "Err - usage" },
    { "ratelimit advert 48 junk", "Err - usage" },
    { "ratelimit clear junk",     "Err - usage" },
    { "stats junk",       "Err - usage" },
    { "chan list 0 junk", "Err - usage" },
    { "chan add #x 00112233445566778899aabbccddeeff junk", "Err - usage" },
    { "chan del Public junk",     "Err - usage" },
  };
  for (const auto& c : cases) {
    EXPECT_EQ(cli(filter, c.cmd), c.usage) << c.cmd;
  }
}

TEST_F(FilterTest, RejectedTailsLeaveTheConfigUntouched) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.setEnabled(true);
  filter.setAdvertRatelimit(48);
  filter.clearAdvertCache();

  // every one of these would have mutated something if the tail were ignored
  EXPECT_EQ(cli(filter, "off junk").substr(0, 5), "Err -");
  EXPECT_TRUE(filter.isEnabled());
  EXPECT_EQ(cli(filter, "clear junk").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(cli(filter, "del 0 junk").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(cli(filter, "move 0 0 junk").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "ratelimit advert 0 junk").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getAdvertRatelimit(), 48);
}

TEST_F(FilterTest, RejectedChanTailsLeaveTheStoreUntouched) {
  // a trailing word on a channel command is a typo, not something to ignore: the
  // channel must neither be added nor deleted
  EXPECT_EQ(cli(filter, "chan add #new 00112233445566778899aabbccddeeff junk"),
            "Err - usage");
  EXPECT_EQ(filter.findChannel("#new"), nullptr);
  ASSERT_NE(filter.findChannel("Public"), nullptr);

  EXPECT_EQ(cli(filter, "chan del Public junk"), "Err - usage");
  ASSERT_NE(filter.findChannel("Public"), nullptr);
  EXPECT_EQ(filter.getNumChannels(), 1);

  // the same commands without the tail still work
  ASSERT_EQ(cli(filter, "chan add #new 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  EXPECT_EQ(cli(filter, "chan del Public"), "OK - chan Public deleted");
  EXPECT_EQ(filter.getNumChannels(), 1);
}

TEST_F(FilterTest, OversizedAndUnbalancedCommandsAreRefusedWhole) {
  // a valid prefix plus an invalid tail must not be applied as the prefix
  std::string long_cmd = "add sender=";
  long_cmd += std::string(300, 'a');
  EXPECT_EQ(cli(filter, long_cmd.c_str()), "Err - usage");
  EXPECT_EQ(filter.getNumRules(), 0);

  EXPECT_EQ(cli(filter, "off \"unterminated"), "Err - usage");
  EXPECT_TRUE(filter.isEnabled());   // nothing was applied

  EXPECT_EQ(cli(filter, "chan add \"a b 00112233445566778899aabbccddeeff"),
            "Err - usage");
  EXPECT_EQ(filter.findChannel("a b 00112233445566778899aabbccddeeff"), nullptr);
}

TEST_F(FilterTest, StatsResetClearsCountersButKeepsRateState) {
  filter.setAdvertRatelimit(48);
  // bank an advert window first, with no rule in the way
  uint8_t key[4] = { 0x11, 0x22, 0x33, 0x44 };
  auto relayed = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, relayed, 1000), FILTER_ACT_ALLOW);
  ASSERT_EQ(filter.getAdvertCacheCount(), 1);

  // then bank a rule hit and some throttle state
  ASSERT_EQ(cli(filter, "add type=advert throttle=60"), "OK - rule 0 added");
  filter.getRule(0)->throttle_seen = true;    // spend the free pass
  uint8_t other_key[4] = { 0x55, 0x66, 0x77, 0x88 };
  auto dropped = makeAdvert(other_key);
  EXPECT_EQ(forwardPacket(filter, dropped, 1000), FILTER_ACT_DROP);
  filter.getRule(0)->throttle_pass = 5;   // a counter
  ASSERT_GT(filter.getRule(0)->hits, 0u);

  EXPECT_EQ(cli(filter, "stats reset"), "OK - filter stats reset");
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getRule(0)->air_ms, 0u);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);
  // throttle_pass is a counter, so it goes with the rest...
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 0u);
  // ... but the RATE state is not: a stats reset must never hand a throttled
  // rule a free pass, which is what throttle_seen/throttle_last_ms carry
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);     // advert history is not a counter
  EXPECT_EQ(filter.getAdvertRatelimit(), 48);
  EXPECT_EQ(cli(filter, "stats").substr(0, 4), "lim:");
  EXPECT_TRUE(filter.getRule(0)->throttle_seen);
  // The invariant, stated behaviourally: throttle=N lets one match per N
  // seconds slip PAST the rule; the rest are decided by it. Right after a reset
  // the window is still open, so this match must be decided — a stats reset buys
  // no extra slips.
  auto within = makeAdvert(other_key);
  EXPECT_EQ(forwardPacket(filter, within, 2000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);

  // once the window has genuinely passed, the next match is the one that slips
  auto after = makeAdvert(other_key);
  EXPECT_EQ(forwardPacket(filter, after, 62000), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 1u);
}

TEST_F(FilterTest, ChanListContinuesWhereItWasCut) {
  // fill the store with long names so the listing cannot fit in one reply
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    std::string name = "longchannel" + std::to_string(i);   // distinct, and long enough to overflow
    std::string add = cli(filter, ("chan add " + name + " 00112233445566778899aabbccddeeff").c_str());
    ASSERT_EQ(add.substr(0, 3), "OK ") << name << " -> " << add;
  }
  ASSERT_EQ(filter.getNumChannels(), FILTER_MAX_CHANNELS);

  // walk the paginated listing to completion: with a store of 32 the listing
  // can span several replies, so keep following the `next=N` markers until the
  // end, collecting pages
  std::string head = cli(filter, "chan list");
  EXPECT_GT(head.size(), 0u);
  size_t next_at = head.find("; next=");
  ASSERT_NE(next_at, std::string::npos) << "a full store must say where to resume";

  int start = atoi(head.substr(next_at + 7).c_str());
  EXPECT_GT(start, 0);
  EXPECT_LT(start, filter.getNumChannels());
  // every visible entry is whole: the marker follows a complete "idx:name:hash"
  EXPECT_EQ(head.find(":") != std::string::npos, true);

  // every page starts at the index the previous marker named, until the store
  // is exhausted and no more continuation is offered
  std::vector<int> seen;
  std::vector<std::string> pages{ head };
  std::string page = head;
  while (true) {
    size_t nxt = page.find("; next=");
    if (nxt == std::string::npos) break;
    int resume = atoi(page.substr(nxt + 7).c_str());
    page = cli(filter, ("chan list " + std::to_string(resume)).c_str());
    pages.push_back(page);
    ASSERT_LT(pages.size(), (size_t)20) << "pagination never terminates";
  }
  // together the pages name every channel exactly once, in order, and never
  // split an entry: each token is a whole "idx:name:hash"
  for (const std::string& p : pages) {
    for (const std::string& tok : splitOnSpace(p)) {
      if (tok.empty() || !isdigit((unsigned char)tok[0])) continue;   // skip the "next=N" marker
      // a whole entry is exactly "idx:name:hash": two colons, and no cut name
      EXPECT_EQ(std::count(tok.begin(), tok.end(), ':'), 2) << "partial entry: " << tok;
      int idx = atoi(tok.substr(0, tok.find(':')).c_str());
      EXPECT_EQ(std::find(seen.begin(), seen.end(), idx), seen.end()) << "repeated index " << idx;
      seen.push_back(idx);
    }
  }
  ASSERT_EQ(seen.size(), (size_t)filter.getNumChannels());
  for (int i = 0; i < filter.getNumChannels(); i++) EXPECT_EQ(seen[i], i) << "coverage gap at " << i;

  // the last page offered no continuation, and past the end is an error
  std::string last = pages.back();
  EXPECT_EQ(last.find("; next="), std::string::npos);
  EXPECT_EQ(cli(filter, ("chan list " + std::to_string(filter.getNumChannels())).c_str()).substr(0, 5), "Err -");
}

TEST_F(FilterTest, ShortStoreListsWithoutAContinuation) {
  // the bare listing keeps its old shape when everything fits
  ASSERT_EQ(cli(filter, "chan add #one 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  std::string all = cli(filter, "chan list");
  EXPECT_EQ(all.find("; next="), std::string::npos);
  EXPECT_NE(all.find("0:Public"), std::string::npos);
  EXPECT_NE(all.find("1:#one"), std::string::npos);
}

// ===================================================================
// CONTENT VERDICT STASH LIFETIME
// ===================================================================
// checkContent() stashes a verdict for the packet being received, and
// checkPacket() consumes it. The stash must never outlive that one receive
// operation, or a verdict can be served to a completely unrelated packet that
// later reuses the same buffer.

TEST_F(FilterTest, PointerMismatchInvalidatesAStashedVerdict) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hello");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto other = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);
  const uint32_t after_content = filter.getRule(0)->hits;

  // a DIFFERENT packet arrives and never gets a content scan of its own
  EXPECT_EQ(forwardPacket(filter, other, 0, nullptr), FILTER_ACT_ALLOW);

  // A must not be able to revive its stale stash: it is rescanned normally, and a
  // content-only predicate has no content to match on this pass
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, after_content);   // not counted a second time
}

TEST_F(FilterTest, UnconsumedVerdictIsClearedByTheNextPacketScan) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hello");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);
  // no checkPacket() for pkt at all — it was dropped before the forwarding hook
  const uint32_t after_content = filter.getRule(0)->hits;

  // a brand new receive starts; the stash must not answer for it
  auto advert = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 0);
  EXPECT_EQ(forwardPacket(filter, advert, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, after_content);   // not revived for an unrelated packet
}

TEST_F(FilterTest, BracketingClearsAVerdictThatNeverReachesTheHook) {
  // this is what MyMesh::onRecvPacket() does around one receive
  auto runReceive = [&](mesh::Packet& pkt) {
    filter.clearContentVerdict();
    forwardPacket(filter, pkt, 0, nullptr);
    filter.clearContentVerdict();
  };

  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  // content drop, then the forwarding hook is never reached (battery/loop/off)
  filter.clearContentVerdict();
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);
  filter.clearContentVerdict();   // receive ends

  // the same buffer address coming back with different content is rescanned
  runReceive(pkt);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
}

TEST_F(FilterTest, EnableToggleInvalidatesAStashedVerdict) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);

  const uint32_t after_content = filter.getRule(0)->hits;
  filter.setEnabled(false);
  filter.setEnabled(true);
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, after_content);
}

TEST_F(FilterTest, RuleMutationInvalidatesAStashedVerdict) {
  auto body = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);

  // remove the matching rule before the packet-level scan runs
  ASSERT_EQ(cli(filter, "del 0"), "OK - rule 0 deleted");
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, ReloadInvalidatesAStashedVerdict) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);

  filter.load(&fs);   // a reload supersedes the rule list
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, PairedContentAndPacketStillCountsExactlyOnce) {
  // the whole point of the stash: within ONE receive, a content drop must be
  // counted once, not twice, and must not be re-ordered
  ASSERT_EQ(cli(filter, "add sender=^Alice$"), "OK - rule 0 added");
  auto body = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  filter.clearContentVerdict();
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr, 10), FILTER_ACT_DROP);
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr, 10), FILTER_ACT_DROP);
  filter.clearContentVerdict();

  EXPECT_EQ(filter.getRule(0)->hits, 1u);          // counted once
  EXPECT_EQ(filter.getAirSavedMs(), 10u);          // billed once
  EXPECT_EQ(filter.getAirEvaluatedMs(), 10u);      // evaluated once
}

TEST_F(FilterTest, SamePointerNewPathAfterACompletedReceiveIsRescanned) {
  // the packet hash excludes route/path, so only the receive bracketing and the
  // pointer+hash guard stop a completed receive's verdict being reused
  ASSERT_EQ(cli(filter, "add path=^10$"), "OK - rule 0 added");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10, 1, 1);   // one hop
  auto chan = channelFromStore(filter, 0);
  uint8_t body[] = { 0, 0, 0, 0, TXT_TYPE_PLAIN, 'h', 'i' };

  filter.clearContentVerdict();
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body, sizeof(body), nullptr);
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_DROP);
  filter.clearContentVerdict();
  const uint32_t after_first = filter.getRule(0)->hits;

  // same buffer, same payload, but the path changed: the verdict for the first
  // receive must not apply to the second
  pkt.setPathHashSizeAndCount(1, 1);
  pkt.path[0] = 0x20;
  filter.clearContentVerdict();
  EXPECT_EQ(forwardPacket(filter, pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, after_first);
}

// ===================================================================
// STAGED SAVE / CRASH RECOVERY
// ===================================================================
// A save must never leave the only good configuration destroyed: the scratch
// file is written and read back before the live one is touched, and the previous
// good file is kept as a backup. At every point a reset can happen, a fresh load
// must yield the complete old config or the complete new one — never a mixture.

TEST_F(FilterTest, SaveLeavesNoScratchOrBackupOnAFreshDevice) {
  filter.addRule();
  filter.markDirty();
  g_mock_millis = CFG_SAVE_DELAY_MS;
  filter.loop(&fs);

  ASSERT_TRUE(fs.exists(CFG_FILE));
  EXPECT_FALSE(fs.exists("/filter_cfg.tmp"));   // promoted, not left behind
  EXPECT_FALSE(fs.exists("/filter_cfg.bak"));   // nothing to back up yet

  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 1);
}

TEST_F(FilterTest, SecondSaveKeepsThePreviousConfigAsBackup) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);

  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  filter.save(&fs);

  ASSERT_TRUE(fs.exists(CFG_FILE));
  ASSERT_TRUE(fs.exists("/filter_cfg.bak"));
  EXPECT_FALSE(fs.exists("/filter_cfg.tmp"));

  // canonical is the new config, backup is the old one
  FilterRules now;
  now.begin(&fs);
  EXPECT_EQ(now.getNumRules(), 2);

  // swapping the canonical away leaves the backup loadable on its own
  fs.files[CFG_FILE] = fs.files["/filter_cfg.bak"];
  FilterRules from_bak;
  from_bak.begin(&fs);
  EXPECT_EQ(from_bak.getNumRules(), 1);
}

TEST_F(FilterTest, LoadFallsBackToBackupWhenCanonicalIsCorrupt) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  filter.save(&fs);   // now: canonical = 2 rules, backup = 1 rule

  // corrupt the canonical beyond use: a bad header
  fs.files[CFG_FILE][2] = 99;   // num_rules over capacity

  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 1);   // the backup, whole
}

TEST_F(FilterTest, RecoveryFromBackupSchedulesARepairSave) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  filter.save(&fs);

  fs.remove(CFG_FILE);   // power loss during promotion: canonical gone, backup fine

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);

  // the recovered-from-backup load must get a good canonical file back
  g_mock_millis += CFG_SAVE_DELAY_MS;
  restored.loop(&fs);
  EXPECT_TRUE(fs.exists(CFG_FILE));
  EXPECT_FALSE(fs.exists("/filter_cfg.tmp"));

  // and a fresh boot now reads the repaired canonical
  FilterRules after;
  after.begin(&fs);
  EXPECT_EQ(after.getNumRules(), 1);
}

TEST_F(FilterTest, OrphanScratchIsIgnoredOnBoot) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);

  // an uncommitted scratch file is not a config: it must be ignored entirely
  fs.files["/filter_cfg.tmp"] = fs.files[CFG_FILE];
  fs.files["/filter_cfg.tmp"].push_back(0xFF);   // even a malformed one

  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 1);   // the canonical, unaffected
}

TEST_F(FilterTest, InvalidCanonicalIsNotPromotedOverAValidBackup) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  filter.save(&fs);   // backup = 1 rule, canonical = 2 rules
  std::vector<uint8_t> good_backup = fs.files["/filter_cfg.bak"];

  fs.files[CFG_FILE][1] = 9;   // corrupt the canonical's header
  ASSERT_EQ(cli(filter, "add hops=[1,2]"), "OK - rule 2 added");
  filter.save(&fs);

  // the valid backup must NOT have been replaced by the corrupt canonical...
  EXPECT_EQ(fs.files["/filter_cfg.bak"].size(), good_backup.size());
  EXPECT_EQ(memcmp(fs.files["/filter_cfg.bak"].data(), good_backup.data(), good_backup.size()), 0);
  // ... and the new canonical is the good config we just wrote (3 rules)
  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 3);
}

TEST_F(FilterTest, FailedScratchWriteKeepsTheOldConfigIntact) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  std::vector<uint8_t> original = fs.files[CFG_FILE];

  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");
  NativeFS broken;
  broken.files[CFG_FILE] = original;
  broken.fail_write = true;      // the scratch write accepts nothing
  filter.save(&broken);

  // the good config is untouched, no scratch is left, nothing was promoted
  EXPECT_EQ(broken.files[CFG_FILE].size(), original.size());
  EXPECT_EQ(memcmp(broken.files[CFG_FILE].data(), original.data(), original.size()), 0);
  EXPECT_FALSE(broken.exists("/filter_cfg.tmp"));
  EXPECT_FALSE(broken.exists("/filter_cfg.bak"));

  // the edit is still pending, so it lands once writing works again
  filter.save(&fs);
  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 2);
}

TEST_F(FilterTest, FailedScratchOpenLeavesTheOldConfigIntact) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  std::vector<uint8_t> original = fs.files[CFG_FILE];

  NativeFS broken;
  broken.files[CFG_FILE] = original;
  broken.fail_open = true;
  filter.save(&broken);
  EXPECT_EQ(broken.write_open_attempts, 1u);   // tried once, gave up
  EXPECT_EQ(broken.files[CFG_FILE].size(), original.size());
  EXPECT_FALSE(broken.exists("/filter_cfg.bak"));
}

TEST_F(FilterTest, CorruptScratchReadbackIsNotPromoted) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  filter.save(&fs);
  std::vector<uint8_t> original = fs.files[CFG_FILE];

  ASSERT_EQ(cli(filter, "add type=txt"), "OK - rule 1 added");

  // a store that accepts the bytes but truncates them models a power loss
  // partway through: the readback must reject it and leave the old config alone
  NativeFS torn;
  torn.files[CFG_FILE] = original;
  torn.truncate_to = 12;
  filter.save(&torn);

  EXPECT_EQ(torn.files[CFG_FILE].size(), original.size());
  EXPECT_EQ(memcmp(torn.files[CFG_FILE].data(), original.data(), original.size()), 0);
  EXPECT_FALSE(torn.exists("/filter_cfg.tmp"));
}

TEST_F(FilterTest, StatsAndRateStateStayRamOnlyAcrossAStagedSave) {
  ASSERT_EQ(cli(filter, "add type=advert throttle=60"), "OK - rule 0 added");
  filter.save(&fs);
  FilterRule* r = filter.getRule(0);
  r->hits = 7;
  r->air_ms = 1234;
  r->throttle_pass = 3;
  filter.setAdvertRatelimit(12);
  filter.markDirty();
  g_mock_millis = CFG_SAVE_DELAY_MS;
  filter.loop(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->hits, 0u);          // never persisted
  EXPECT_EQ(restored.getRule(0)->air_ms, 0u);
  EXPECT_EQ(restored.getRule(0)->throttle_pass, 0u);
  EXPECT_EQ(restored.getRule(0)->throttle, 60);      // config is persisted
  EXPECT_EQ(restored.getAdvertRatelimit(), 12);
}

// ===================================================================
// OLD-CONFIG BYTE FIXTURES — temporary, removed with the migration path
// ===================================================================
// These are the layouts older firmware actually wrote, written out as literal
// byte values. They deliberately do NOT derive from FilterRule: the old
// transmute helper built a v3/v4/v5 file by trimming a freshly saved v6 record,
// so it moved with the struct and could never catch the struct changing under
// an old config. The offsets below are historical facts. Delete this section
// together with the v3..v6 branches in load().

// One rule record of `bytes` length, carrying: enabled, drop, type=advert,
// hops=[2,4], sender="Bot", text="hi", region=TestNorth, prob=50,
// throttle=1000 s. Fields past `bytes` do not exist in that version, which is
// the point.
static std::vector<uint8_t> oldRuleRecord(size_t bytes) {
  std::vector<uint8_t> rec(bytes, 0);
  rec[0] = 1;                     // enabled
  rec[1] = FILTER_ACT_DROP;       // action
  rec[2] = FILTER_TYPE_ADVERT;    // type_mask
  rec[4] = 2;                     // hops.lo
  rec[6] = 4;                     // hops.hi
  rec[8] = FILTER_IV_LO_INC | FILTER_IV_HI_INC;
  memcpy(&rec[50], "Bot", 3);     // sender
  memcpy(&rec[74], "hi", 2);      // text
  if (bytes >= FILTER_RULE_V4_BYTES) {
    memcpy(&rec[122], "TestNorth", 9);   // regions: absent in v3
    rec[154] = 50;                       // prob
  }
  if (bytes >= FILTER_RULE_V6_BYTES) {
    rec[156] = 0xE8;                     // throttle = 1000 s, little-endian
    rec[157] = 0x03;
  }
  return rec;
}

// The provisioned Public channel: 16-byte well-known PSK, tag 0x11.
static std::vector<uint8_t> oldChannelRecord() {
  std::vector<uint8_t> ch(FILTER_CHAN_PERSIST_BYTES, 0);
  const uint8_t psk[16] = { 0x8b, 0x33, 0x87, 0xe9, 0xc5, 0xcd, 0xea, 0x6a,
                            0xc9, 0xe5, 0xed, 0xba, 0xa1, 0x15, 0xcd, 0x72 };
  memcpy(&ch[0], "Public", 6);
  memcpy(&ch[16], psk, sizeof(psk));
  ch[48] = 16;    // secret_len
  ch[49] = 0x11;  // sha256(psk)[0]: the 1-byte on-air tag
  return ch;
}

// A complete config file: header(5) + ratelimit(2) + rule records + channels.
static std::vector<uint8_t> oldCfgFile(uint8_t ver, size_t rule_bytes,
                                       const std::vector<std::vector<uint8_t>>& chans,
                                       uint16_t rl_hours = 0) {
  std::vector<uint8_t> f;
  f.push_back(ver);
  f.push_back(1);                                  // enabled
  f.push_back(1);                                  // num_rules
  f.push_back((uint8_t)chans.size());              // num_channels
  f.push_back(0);                                  // spare
  f.push_back((uint8_t)(rl_hours & 0xFF));
  f.push_back((uint8_t)(rl_hours >> 8));
  const std::vector<uint8_t> rec = oldRuleRecord(rule_bytes);
  f.insert(f.end(), rec.begin(), rec.end());
  for (const auto& c : chans) f.insert(f.end(), c.begin(), c.end());
  return f;
}

// ---------------------------------------------------------------- rule management

TEST_F(FilterTest, AddRuleDefaultsAndCapacity) {
  for (int i = 0; i < FILTER_MAX_RULES; i++) {
    FilterRule* r = filter.addRule();
    ASSERT_NE(r, nullptr);
    EXPECT_TRUE(r->enabled);
    EXPECT_EQ(r->action, FILTER_ACT_DROP);   // default action
  }
  EXPECT_EQ(filter.getNumRules(), FILTER_MAX_RULES);
  EXPECT_EQ(filter.addRule(), nullptr);   // store full
}

TEST_F(FilterTest, DelRuleShiftsLaterRules) {
  FilterRule* a = filter.addRule();
  FilterRule* b = filter.addRule();
  a->hops.lo = 11; a->hops.flags = FILTER_IV_LO_INC | FILTER_IV_HI_INC; a->hops.hi = 11;
  b->hops.lo = 22; b->hops.flags = FILTER_IV_LO_INC | FILTER_IV_HI_INC; b->hops.hi = 22;

  filter.delRule(0);
  ASSERT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(filter.getRule(0)->hops.lo, 22);   // b shifted into slot 0
}

TEST_F(FilterTest, ClearRulesKeepsChannels) {
  ASSERT_EQ(cli(filter, "chan add #keepme").substr(0, 3), "OK ");
  filter.addRule();
  filter.clearRules();
  EXPECT_EQ(filter.getNumRules(), 0);
  EXPECT_NE(filter.findChannel("#keepme"), nullptr);   // channels survive a clear
}

// ---------------------------------------------------------------- persistence roundtrip

TEST_F(FilterTest, SaveLoadRoundtripPreservesConfig) {
  filter.setAdvertRatelimit(5);
  ASSERT_EQ(cli(filter, "chan add #chan32 aabbccddeeff00112233445566778899aabbccddeeff00112233445566778899").substr(0, 3), "OK ");
  ASSERT_EQ(cli(filter, "add chan=#chan32 hops=[2,*] type=txt,data region=TestNorth,unscoped action=forward sender=^X text=^y"),
            "OK - rule 0 added");
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);   // existing config: no fresh provisioning

  EXPECT_EQ(restored.getAdvertRatelimit(), 5);
  EXPECT_TRUE(restored.isEnabled());
}

TEST_F(FilterTest, SaveLoadRoundtripPreservesPathAndIntervals) {
  ASSERT_EQ(cli(filter, "add path=^A1B2>CC$ hsize=1,2 len=[10,20] chanhash=AA snr=[-3,0.5]"),
            "OK - rule 0 added");
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  FilterRule* r = restored.getRule(0);
  EXPECT_EQ(r->path.count, 2);
  EXPECT_EQ(r->path.pos, FILTER_PATH_FIRST | FILTER_PATH_LAST);
  EXPECT_EQ(r->path.len[0], 2);
  EXPECT_EQ(r->path.bytes[0][0], 0xA1);
  EXPECT_EQ(r->path.bytes[0][1], 0xB2);
  EXPECT_EQ(r->path.len[1], 1);
  EXPECT_EQ(r->path.bytes[1][0], 0xCC);
  EXPECT_EQ(r->hash_size_mask, 0x03);
  EXPECT_EQ(r->len.lo, 10);
  EXPECT_EQ(r->len.hi, 20);
  EXPECT_EQ(r->chan_flags, FILTER_CHANFLG_HASH_SET);
  EXPECT_EQ(r->chan_hash, 0xAA);
  EXPECT_EQ(r->snr.lo, (uint16_t)(int16_t)-12);
  EXPECT_EQ(r->snr.hi, 2);

  // behaviourally: the restored rule still matches the same packet shape
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 15, 2, 2);
  pkt.path[0] = 0xA1; pkt.path[1] = 0xB2;   // ^A1B2 whole-path anchor
  pkt.path[2] = 0xCC;                       // >CC$ last entry (1-byte prefix vs hsz=2)
  pkt.payload[0] = 0xAA;
  EXPECT_EQ(restored.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, StatsAreNeverPersisted) {
  filter.addRule();
  filter.getRule(0)->hits = 777;
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->hits, 0u);   // hits live in RAM only
}

TEST_F(FilterTest, NewPayloadTypesRoundTrip) {
  expectOk(filter, "add type=req,anonreq,msg");
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->type_mask,
            FILTER_TYPE_REQ | FILTER_TYPE_ANON_REQ | FILTER_TYPE_TXT_MSG);
}

TEST_F(FilterTest, ThrottleV6RoundTrip) {
  expectOk(filter, "add type=advert throttle=60");
  expectOk(filter, "add type=advert throttle=65535");
  filter.getRule(0)->throttle_pass = 7;
  filter.getRule(0)->throttle_seen = true;
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 2);
  EXPECT_EQ(restored.getRule(0)->throttle, 60);
  EXPECT_EQ(restored.getRule(1)->throttle, 65535);
  // rate state is RAM-only, like hits
  EXPECT_EQ(restored.getRule(0)->throttle_pass, 0u);
  EXPECT_FALSE(restored.getRule(0)->throttle_seen);
}

TEST_F(FilterTest, ResetStatsClearsPassButNotBudget) {
  expectOk(filter, "add type=advert throttle=60");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);
  ASSERT_EQ(filter.checkPacket(&pkt, 1000, nullptr), FILTER_ACT_ALLOW);   // pass stamps the clock
  ASSERT_EQ(filter.checkPacket(&pkt, 5000, nullptr), FILTER_ACT_DROP);

  filter.resetStats();
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 0u);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  // the clock is deliberately NOT reset: stats never grant a free pass
  EXPECT_EQ(filter.checkPacket(&pkt, 5000, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 0u);
}

TEST_F(FilterTest, DisabledStatePersists) {
  filter.setEnabled(false);
  filter.save(&fs);
  FilterRules restored;
  restored.begin(&fs);
  EXPECT_FALSE(restored.isEnabled());
}

TEST_F(FilterTest, BeginProvisionsPublicChannelOnFreshNode) {
  NativeFS fresh;
  FilterRules f;
  f.begin(&fresh);
  ASSERT_EQ(f.getNumChannels(), 1);
  FilterChannel* pub = f.getChannel(0);
  EXPECT_STREQ(pub->name, "Public");
  EXPECT_EQ(pub->secret_len, 16);
  // hash is sha256(secret)[0] (native build uses the deterministic SHA256 mock)
  uint8_t expect_hash;
  mesh::Utils::sha256(&expect_hash, sizeof(expect_hash), pub->secret, pub->secret_len);
  EXPECT_EQ(pub->hash, expect_hash);

  // second begin() on the same store must not duplicate
  f.begin(&fresh);
  EXPECT_EQ(f.getNumChannels(), 1);
}

// ---------------------------------------------------------------- version upgrades

TEST_F(FilterTest, V3ConfigUpgradesToV4) {
  // a v3 store: one rule with hops=[2,4], one channel (Public), ratelimit 7
  fs.files[CFG_FILE] = oldCfgFile(3, FILTER_RULE_V3_BYTES, { oldChannelRecord() }, 7);

  FilterRules upgraded;
  upgraded.begin(&fs);
  ASSERT_EQ(upgraded.getNumRules(), 1);
  FilterRule* r = upgraded.getRule(0);
  EXPECT_EQ(r->hops.flags, FILTER_IV_LO_INC | FILTER_IV_HI_INC);
  EXPECT_EQ(r->hops.lo, 2);
  EXPECT_EQ(r->hops.hi, 4);
  EXPECT_EQ(r->regions[0], 0);              // v4-only field reset, not garbage
  ASSERT_EQ(upgraded.getNumChannels(), 1);
  EXPECT_STREQ(upgraded.getChannel(0)->name, "Public");
  EXPECT_EQ(upgraded.getAdvertRatelimit(), 7);
}

TEST_F(FilterTest, V6FixtureLoadsWithEverySettingIntact) {
  fs.files[CFG_FILE] = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() }, 7);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  ASSERT_EQ(restored.getNumChannels(), 1);
  FilterRule* r = restored.getRule(0);
  EXPECT_TRUE(r->enabled);
  EXPECT_EQ(r->action, FILTER_ACT_DROP);
  EXPECT_EQ(r->type_mask, FILTER_TYPE_ADVERT);
  EXPECT_STREQ(r->sender, "Bot");
  EXPECT_STREQ(r->text, "hi");
  EXPECT_STREQ(r->regions, "TestNorth");
  EXPECT_EQ(r->prob, 50);
  EXPECT_EQ(r->throttle, 1000);        // current version carries it
  EXPECT_EQ(r->hits, 0u);              // stats are never persisted
  EXPECT_EQ(restored.getAdvertRatelimit(), 7);
  EXPECT_STREQ(restored.getChannel(0)->name, "Public");
  EXPECT_EQ(restored.getChannel(0)->secret_len, 16);
}

TEST_F(FilterTest, V5FixtureKeepsProbAndRegionsWithThrottleZero) {
  // v5 records end where `throttle` begins (156 B): throttle reads back as 0
  // (= no limit) and the dead padding byte must not leak into it
  std::vector<uint8_t> f = oldCfgFile(5, FILTER_RULE_V4_BYTES, { oldChannelRecord() });
  f[7 + FILTER_RULE_V4_BYTES - 1] = 0xFF;   // dead tail byte, not guaranteed
  fs.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  FilterRule* r = restored.getRule(0);
  EXPECT_EQ(r->prob, 50);                  // v5 keeps prob
  EXPECT_EQ(r->throttle, 0);
  EXPECT_STREQ(r->regions, "TestNorth");   // region= survives the v3 wipe
  EXPECT_EQ(r->hits, 0u);
}

TEST_F(FilterTest, V4FixtureZerosProbButKeepsRegions) {
  // v4 shares the 156 B layout, but its prob byte is not format-guaranteed: it
  // must read as 0, while the region list survives (the v3 wipe is v3-only)
  std::vector<uint8_t> f = oldCfgFile(4, FILTER_RULE_V4_BYTES, { oldChannelRecord() });
  f[7 + 154] = 0xFF;                       // old padding byte, not guaranteed
  f[7 + 155] = 0xFF;
  fs.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  FilterRule* r = restored.getRule(0);
  EXPECT_EQ(r->prob, 0);                   // unset = always (100 %)
  EXPECT_EQ(r->throttle, 0);
  EXPECT_STREQ(r->regions, "TestNorth");   // not wiped
  EXPECT_EQ(r->hits, 0u);
}

TEST_F(FilterTest, V3FixtureWipesRegionsAndHasNoProbOrThrottle) {
  // v3 records end where `regions` begins (124 B): the old trailing padding
  // bytes get dragged into regions[0..1], so the whole field must be zeroed
  std::vector<uint8_t> f = oldCfgFile(3, FILTER_RULE_V3_BYTES, { oldChannelRecord() });
  f[7 + 122] = 0xFF;                       // padding that must NOT become a region
  f[7 + 123] = 0xFF;
  fs.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  FilterRule* r = restored.getRule(0);
  EXPECT_STREQ(r->regions, "");            // wiped, not a garbage region
  EXPECT_EQ(r->prob, 0);
  EXPECT_EQ(r->throttle, 0);
  EXPECT_STREQ(r->sender, "Bot");          // everything inside the record survives
  EXPECT_STREQ(r->text, "hi");
}

// ---------------------------------------------------------------- v7: capacity, high types, CRC

static std::vector<uint8_t> namedChannelRecord(const char* name) {
  std::vector<uint8_t> ch(FILTER_CHAN_PERSIST_BYTES, 0);
  memcpy(&ch[0], name, strlen(name));
  memset(&ch[16], 0xAB, 16);
  ch[48] = 16;    // secret_len
  ch[49] = 0x22;  // on-air tag
  return ch;
}

TEST_F(FilterTest, V6RuleRelocatesIntoV7) {
  // a v6 rule exercising every relocated field: chan_mask must arrive
  // zero-extended into the u32 field (bit 8 must stay bit 8), and
  // sender/text/regions/prob/throttle must land at their new offsets
  std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES,
      { oldChannelRecord(), namedChannelRecord("c1"), namedChannelRecord("c2"),
        namedChannelRecord("c3"), namedChannelRecord("c4"), namedChannelRecord("c5"),
        namedChannelRecord("c6"), namedChannelRecord("c7"), namedChannelRecord("c8") });
  f[7 + 46] = 0x05;                        // chan_mask u16: bits 0, 2 and 8
  f[7 + 47] = 0x01;
  fs.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  ASSERT_EQ(restored.getNumChannels(), 9);
  FilterRule* r = restored.getRule(0);
  EXPECT_EQ(r->chan_mask, 0x0105u);        // zero-extended, not shifted
  EXPECT_EQ(r->type_mask, FILTER_TYPE_ADVERT);
  EXPECT_EQ(r->type_mask_hi, 0);
  EXPECT_STREQ(r->sender, "Bot");
  EXPECT_STREQ(r->text, "hi");
  EXPECT_STREQ(r->regions, "TestNorth");
  EXPECT_EQ(r->prob, 50);
  EXPECT_EQ(r->throttle, 1000);
}

TEST_F(FilterTest, HighPayloadTypesRoundTripAndMatch) {
  ASSERT_EQ(cli(filter, "add type=path,trace,multipart,control,raw"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->type_mask, 0);
  // the hi byte holds bits 8..15, i.e. the high half of the 16-bit mask
  EXPECT_EQ(filter.getRule(0)->type_mask_hi,
            (FILTER_TYPE_PATH | FILTER_TYPE_TRACE | FILTER_TYPE_MULTIPART |
             FILTER_TYPE_CONTROL | FILTER_TYPE_RAW) >> 8);
  EXPECT_NE(cli(filter, "get 0").find(" type=path,trace,multipart,control,raw"), std::string::npos);

  auto p = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_PATH);
  auto t = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_TRACE);
  auto m = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_MULTIPART);
  auto c = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_CONTROL);
  auto raw = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_RAW_CUSTOM);
  auto txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  EXPECT_EQ(filter.checkPacket(&p, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&t, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&m, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&c, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&raw, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&txt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 5u);

  filter.save(&fs);
  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->type_mask, 0);
  EXPECT_EQ(restored.getRule(0)->type_mask_hi,
            (FILTER_TYPE_PATH | FILTER_TYPE_TRACE | FILTER_TYPE_MULTIPART |
             FILTER_TYPE_CONTROL | FILTER_TYPE_RAW) >> 8);
}

TEST_F(FilterTest, V7CapacityRoundTrip) {
  // fill the channel store: Public + 31 more
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    ASSERT_EQ(cli(filter, ("chan add #c" + std::to_string(i)).c_str()).substr(0, 3), "OK ");
  }
  EXPECT_EQ(filter.getNumChannels(), FILTER_MAX_CHANNELS);

  // a rule pointing at channel #c20 exercises chan_mask bits above 16
  ASSERT_EQ(cli(filter, "add chan=#c20"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->chan_mask, 1u << filter.indexOfChannel("#c20"));
  for (int i = 1; i < FILTER_MAX_RULES; i++) {
    ASSERT_EQ(cli(filter, "add type=advert").substr(0, 3), "OK ");
  }
  EXPECT_EQ(cli(filter, "add type=advert"), "Err - full");
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), FILTER_MAX_RULES);
  ASSERT_EQ(restored.getNumChannels(), FILTER_MAX_CHANNELS);
  EXPECT_EQ(restored.getRule(0)->chan_mask, 1u << restored.indexOfChannel("#c20"));
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  int idx = restored.indexOfChannel("#c20");
  EXPECT_EQ(restored.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(restored, idx),
                                  nullptr, 0, nullptr),
            FILTER_ACT_DROP);   // still matches the same named channel
}

TEST_F(FilterTest, V7PatternLengthsRoundTrip) {
  // patterns long enough to fill the widened storage, spelled with character
  // classes so they stay within the vendored engine's 30-symbol budget; one
  // more character is refused at the storage check
  std::string s31;
  while (s31.size() + 3 <= 31) s31 += "[a]";
  s31 += "a";                     // 31 chars
  // 19 classes (2 class-buffer bytes each, 39 < 40) + 2 escapes + 2 literals:
  // 63 chars within the engine's symbol and class-buffer budgets
  std::string t63;
  while (t63.size() + 3 <= 57) t63 += "[b]";
  t63 += "\\d\\dab";               // 63 chars total
  std::string s32 = s31 + "a", t64 = t63 + "b";
  ASSERT_EQ(cli(filter, ("add sender=" + s31).c_str()).substr(0, 3), "OK ");
  EXPECT_EQ(cli(filter, ("add sender=" + s32).c_str()).substr(0, 4), "Err ");
  ASSERT_EQ(cli(filter, ("add text=" + t63).c_str()).substr(0, 3), "OK ");
  EXPECT_EQ(cli(filter, ("add text=" + t64).c_str()).substr(0, 4), "Err ");
  filter.save(&fs);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 2);
  EXPECT_STREQ(restored.getRule(0)->sender, s31.c_str());
  EXPECT_STREQ(restored.getRule(1)->text, t63.c_str());
}

TEST_F(FilterTest, V7CrcDetectsCorruptedRecords) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=txt");
  filter.save(&fs);
  const size_t R0 = 7, R1 = 7 + FILTER_RULE_V7_BYTES;

  // flip one payload byte of rule 1: the CRC fails, the rule list ends there,
  // and the valid prefix (rule 0) still loads
  {
    NativeFS bad;
    bad.files[CFG_FILE] = fs.files[CFG_FILE];
    bad.files[CFG_FILE][R1 + 2] ^= 0x01;
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumRules(), 1);
    EXPECT_EQ(restored.getRule(0)->type_mask, FILTER_TYPE_ADVERT);
  }
  // flipping a CRC byte is caught the same way
  {
    NativeFS bad;
    bad.files[CFG_FILE] = fs.files[CFG_FILE];
    bad.files[CFG_FILE][R1 + FILTER_RULE_V7_PAYLOAD] ^= 0xFF;
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumRules(), 1);
  }
  // corrupting rule 0 ends the list before anything loads
  {
    NativeFS bad;
    bad.files[CFG_FILE] = fs.files[CFG_FILE];
    bad.files[CFG_FILE][R0 + 100] ^= 0xFF;
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumRules(), 0);
  }
}

// patch one byte of rule 0's v7 record and re-attach a valid CRC-16 over the
// payload, so the byte's own check is exercised without the CRC masking it
static void patchRule0Byte(std::vector<uint8_t>& f, size_t off, uint8_t v) {
  f[7 + off] = v;
  uint16_t crc = crc16_ccitt(&f[7], FILTER_RULE_V7_PAYLOAD);
  f[7 + 188] = (uint8_t)(crc & 0xFF);
  f[7 + 189] = (uint8_t)(crc >> 8);
}

// The pad byte 187 is format-guaranteed zero in v7: with a VALID CRC a nonzero
// pad byte must still be refused (the CRC is over the payload including it,
// so recompute one to isolate the pad check from the CRC check).
TEST_F(FilterTest, V7RejectsNonzeroPadByte) {
  expectOk(filter, "add type=advert");
  filter.save(&fs);
  std::vector<uint8_t> f = fs.files[CFG_FILE];
  patchRule0Byte(f, 187, 1);
  NativeFS bad;
  bad.files[CFG_FILE] = f;
  FilterRules restored;
  restored.begin(&bad);
  EXPECT_EQ(restored.getNumRules(), 0);
}

TEST_F(FilterTest, V7RejectsUndefinedHighTypeBits) {
  // bits 12..14 are undefined in Packet.h: even with a valid CRC the record
  // must be refused
  expectOk(filter, "add type=advert");
  filter.save(&fs);
  std::vector<uint8_t> f = fs.files[CFG_FILE];
  patchRule0Byte(f, 186, 0x70);
  NativeFS bad;
  bad.files[CFG_FILE] = f;
  FilterRules restored;
  restored.begin(&bad);
  EXPECT_EQ(restored.getNumRules(), 0);
}

// A config file is untrusted input: each of these records contains a field this
// firmware could never have written, and none of them may become a live rule.
// Rule-record byte offsets, in the frozen layout: path occupies 22..43 as
// bytes[4][4] (22..37), len[4] (38..41), count (42), pos (43); hash_size_mask
// is 44; chan_mask 46..47; chan_hash 48; chan_flags 49; sender 50; text 74;
// regions 122; prob 154; throttle 156.
TEST_F(FilterTest, MalformedRuleRecordsAreRejectedNotSanitised) {
  struct Case { const char* what; size_t off; uint8_t val; };
  const Case cases[] = {
    { "enabled byte above 1",            0,   2 },
    { "action neither drop/forward",     1,   0 },
    // (type_mask has no undefined bit left in its byte: every payload type
    // 0x00..0x07 is nameable; the unreachable high bits live in a v7 field)
    { "undefined route_mask bit",        3,   0x80 },
    { "undefined interval flag",         8,   0x20 },
    { "path count beyond its slots",     42,  FILTER_PATH_HASH_SLOTS + 1 },
    { "undefined path anchor",           43,  0x80 },
    { "undefined hash_size_mask bit",    44,  0x80 },
    { "undefined chan_flags bit",        49,  0x80 },
    { "prob above 100",                  154, 200 },
  };

  for (const auto& c : cases) {
    std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() });
    f[7 + c.off] = c.val;
    NativeFS bad;
    bad.files[CFG_FILE] = f;

    FilterRules restored;
    restored.begin(&bad);
    // the record is rejected, so the valid prefix is empty
    EXPECT_EQ(restored.getNumRules(), 0) << c.what;
  }
}

// A rejected rule record must not drag the channel records out of alignment:
// sizes are fixed, so the records after it are still consumed and the channels
// that follow a bad rule still load. Reading channels from the middle of a rule
// record would adopt that rule's bytes as a channel.
TEST_F(FilterTest, RejectedRuleRecordDoesNotShiftTheChannelRecords) {
  std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() });
  f[2] = 2;   // num_rules = 2
  // the second rule record, placed where the header now says it is
  const std::vector<uint8_t> rec2 = oldRuleRecord(FILTER_RULE_V6_BYTES);
  f.insert(f.end() - FILTER_CHAN_PERSIST_BYTES, rec2.begin(), rec2.end());
  f[7] = 2;   // rule 0's enabled byte: a value a bool could never hold
  NativeFS bad;
  bad.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&bad);
  EXPECT_EQ(restored.getNumRules(), 0);          // the bad record ends the rule list
  ASSERT_EQ(restored.getNumChannels(), 1);        // ... and the channel still loads
  EXPECT_STREQ(restored.getChannel(0)->name, "Public");
  EXPECT_EQ(restored.getChannel(0)->secret_len, 16);
}

TEST_F(FilterTest, UnterminatedStoredStringRejectsTheRecord) {
  // sender/text/regions are fixed-size char arrays; a record whose bytes fill
  // one end to end has no NUL and would be read past its storage. This is a
  // v6-era fixture, so the widths are the v6 ones (migration must not mask a
  // string the old firmware could never have written).
  for (size_t off : { (size_t)50, (size_t)74, (size_t)122 }) {
    std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() });
    const size_t width = (off == 50) ? 24   // v6 sender[24]
                       : (off == 74) ? 48   // v6 text[48]
                                     : 32;  // regions[32], unchanged since v4
    for (size_t i = 0; i < width; i++) f[7 + off + i] = 'x';
    NativeFS bad;
    bad.files[CFG_FILE] = f;

    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumRules(), 0) << "unterminated field at offset " << off;
  }
}

TEST_F(FilterTest, MalformedChannelRecordIsRejected) {
  {   // empty name: a slot no rule and no `chan del <name>` could ever reach
    std::vector<uint8_t> ch = oldChannelRecord();
    ch[0] = 0;
    NativeFS bad;
    bad.files[CFG_FILE] = oldCfgFile(6, FILTER_RULE_V6_BYTES, { ch });
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumChannels(), 0);
  }
  {   // key length this firmware never writes
    std::vector<uint8_t> ch = oldChannelRecord();
    ch[48] = 17;
    NativeFS bad;
    bad.files[CFG_FILE] = oldCfgFile(6, FILTER_RULE_V6_BYTES, { ch });
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumChannels(), 0);
  }
}

TEST_F(FilterTest, BadHeaderRejectsTheWholeFile) {
  // the header describes the file's SHAPE: if it lies, we no longer know where
  // the records are, so nothing is adopted rather than guessed at
  struct Case { const char* what; size_t off; uint8_t val; };
  const Case cases[] = {
    { "enabled byte above 1",     1, 2 },
    { "more rules than capacity", 2, FILTER_MAX_RULES + 1 },
    { "more channels than capacity", 3, FILTER_MAX_CHANNELS + 1 },
  };
  for (const auto& c : cases) {
    std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() });
    f[c.off] = c.val;
    NativeFS bad;
    bad.files[CFG_FILE] = f;
    FilterRules restored;
    restored.begin(&bad);
    EXPECT_EQ(restored.getNumRules(), 0) << c.what;
    EXPECT_EQ(restored.getNumChannels(), 0) << c.what;
  }

  // a ratelimit window outside the documented range is refused too
  std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() }, 5);
  f[5] = 0xFF; f[6] = 0x03;   // 1023 h, above the 720 h maximum
  NativeFS bad;
  bad.files[CFG_FILE] = f;
  FilterRules restored;
  restored.begin(&bad);
  EXPECT_EQ(restored.getNumRules(), 0);
  EXPECT_EQ(restored.getAdvertRatelimit(), 0);
}

TEST_F(FilterTest, RuleReferencingAnAbsentChannelIsConfinedNotWidened) {
  // a rule may name a channel the file did not store; the surviving mask must be
  // confined to channels that exist, and must never widen into a catch-all
  std::vector<uint8_t> f = oldCfgFile(6, FILTER_RULE_V6_BYTES, { oldChannelRecord() });
  f[7 + 46] = 0xFF; f[7 + 47] = 0xFF;   // chan_mask: every bit
  f[7 + 49] = FILTER_CHANFLG_MASK_SET;  // MASK_SET with channels that exist
  NativeFS one;
  one.files[CFG_FILE] = f;

  FilterRules restored;
  restored.begin(&one);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getNumChannels(), 1);
  EXPECT_EQ(restored.getRule(0)->chan_mask, 0x01);   // only the stored channel

  // ... and with no channel stored at all, MASK_SET + empty mask stays inert
  std::vector<uint8_t> g = oldCfgFile(6, FILTER_RULE_V6_BYTES, {});
  g[7 + 49] = FILTER_CHANFLG_MASK_SET;
  NativeFS none;
  none.files[CFG_FILE] = g;
  FilterRules r2;
  r2.begin(&none);
  ASSERT_EQ(r2.getNumRules(), 1);
  EXPECT_EQ(r2.getRule(0)->chan_mask, 0);
  EXPECT_NE(r2.getRule(0)->chan_flags & FILTER_CHANFLG_MASK_SET, 0);   // still set, matches nothing
}

// A failed save must stay pending but back off: due() staying true on every
// loop would reopen and truncate the file at firmware-loop speed.
TEST_F(FilterTest, FailedSaveRetriesSlowlyNotEveryLoop) {
  filter.addRule();
  filter.markDirty();

  NativeFS broken;
  broken.fail_open = true;   // every open for writing fails
  g_mock_millis = CFG_SAVE_DELAY_MS;
  for (int i = 0; i < 100; i++) filter.loop(&broken);   // high loop frequency

  // 100 loops in the same instant must NOT mean 100 open attempts: a failing
  // filesystem used to be opened and truncated at firmware-loop speed
  EXPECT_LE(broken.write_open_attempts, 1u);
  EXPECT_FALSE(broken.exists(CFG_FILE));

  // once the delay has passed again it tries again, and succeeds when it can
  g_mock_millis += CFG_SAVE_DELAY_MS;
  filter.loop(&fs);
  EXPECT_TRUE(fs.exists(CFG_FILE));
  EXPECT_GT(fs.files[CFG_FILE].size(), 0u);
}

TEST_F(FilterTest, FailedWriteKeepsTheEditPending) {
  filter.addRule();
  filter.markDirty();

  NativeFS broken;
  broken.fail_write = true;   // opens fine, accepts nothing
  g_mock_millis = CFG_SAVE_DELAY_MS;
  filter.loop(&broken);
  // a partial write must not be mistaken for a committed config
  EXPECT_TRUE(broken.files[CFG_FILE].empty());

  broken.fail_write = false;
  g_mock_millis += CFG_SAVE_DELAY_MS;
  filter.loop(&broken);
  EXPECT_GT(broken.files[CFG_FILE].size(), 0u);
}

TEST_F(FilterTest, RetryDelaySurvivesAMillisWrap) {
  // stamp an edit just before the 32-bit wrap, then let the delay elapse across
  // it: the retry must still become due exactly once the delay has passed, and
  // not before — the elapsed time has to be computed in 32 bits
  filter.addRule();
  g_mock_millis = 0xFFFFFF00u;   // ~256 ms before UINT32_MAX
  filter.markDirty();            // the edit is stamped just before the wrap

  g_mock_millis = 0xFFFFFFFFu;
  filter.loop(&fs);              // 255 ms elapsed: still inside the delay
  EXPECT_FALSE(fs.exists(CFG_FILE));

  g_mock_millis += 1;            // wrapped to 0
  filter.loop(&fs);
  EXPECT_FALSE(fs.exists(CFG_FILE));   // 256 ms: still inside the delay

  g_mock_millis += CFG_SAVE_DELAY_MS;     // now past it, measured across the wrap
  filter.loop(&fs);
  EXPECT_TRUE(fs.exists(CFG_FILE));
}

TEST_F(FilterTest, ReloadCancelsPendingEdits) {
  filter.addRule();
  filter.markDirty();
  g_mock_millis = CFG_SAVE_DELAY_MS;

  filter.load(&fs);   // the file decides everything; a pending edit must not survive it
  filter.loop(&fs);
  EXPECT_FALSE(fs.exists(CFG_FILE));   // nothing resurrected a pre-load edit
}

TEST_F(FilterTest, DebounceAndWrapBoundaries) {
  filter.addRule();
  filter.markDirty();
  g_mock_millis = 0;
  filter.loop(&fs);
  EXPECT_FALSE(fs.exists(CFG_FILE));   // 0 ms: inside the debounce

  g_mock_millis = CFG_SAVE_DELAY_MS - 1;
  filter.loop(&fs);
  EXPECT_FALSE(fs.exists(CFG_FILE));   // one millisecond short

  g_mock_millis += 1;
  filter.loop(&fs);
  EXPECT_TRUE(fs.exists(CFG_FILE));    // exactly the delay
}

TEST_F(FilterTest, UnknownConfigVersionDiscarded) {
  filter.addRule();
  filter.setEnabled(false);
  filter.save(&fs);
  auto full = fs.files[CFG_FILE];

  // accepted window is 3..7: a future v8 (downgrade guard) and the long-dead
  // v0/v2 are discarded, and the node starts with defaults
  for (uint8_t ver : { 0, 2, 8, 9 }) {
    fs.files[CFG_FILE] = full;
    fs.files[CFG_FILE][0] = ver;

    FilterRules restored;
    restored.begin(&fs);
    EXPECT_EQ(restored.getNumRules(), 0) << "version " << (int)ver;
    EXPECT_TRUE(restored.isEnabled()) << "version " << (int)ver;   // defaults
  }
}

TEST_F(FilterTest, LoadResetsStateTheFileCannotCarry) {
  filter.setAdvertRatelimit(9);
  filter.setEnabled(false);
  filter.addRule();
  fs.remove(CFG_FILE);   // nothing to load

  filter.load(&fs);      // a reload must not inherit anything from before
  EXPECT_EQ(filter.getAdvertRatelimit(), 0);   // was left at 9
  EXPECT_TRUE(filter.isEnabled());             // was left off
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, TruncatedConfigAdoptsOnlyCompleteRecords) {
  filter.setAdvertRatelimit(3);
  filter.addRule();
  filter.addRule();
  filter.save(&fs);

  // header promises 2 rules but the file stops after the first
  auto& blob = fs.files[CFG_FILE];
  blob[2] = 2;   // num_rules = 2
  blob.resize(7 + FILTER_RULE_V7_BYTES);   // cut after rule 0

  FilterRules restored;
  restored.begin(&fs);
  // Rule 0 arrived whole, so it is kept; rule 1 never arrived, so there is no
  // half-built second rule. Records are fixed-size, so the valid PREFIX is what
  // loads — surviving rules keep their indices.
  EXPECT_EQ(restored.getNumRules(), 1);
}

TEST_F(FilterTest, TruncatedConfigNeverYieldsAHalfRecordAtAnyLength) {
  // fuzz-lite: cut the saved blob at every byte offset. Whatever the length, the
  // loader must adopt only records that fully arrived, in order, and never a
  // partial one.
  filter.setAdvertRatelimit(5);
  ASSERT_EQ(cli(filter, "add type=advert hops=[1,2] path=10>20 prob=50"), "OK - rule 0 added");
  ASSERT_EQ(cli(filter, "chan add #x aabbccddeeff00112233445566778899").substr(0, 3), "OK ");
  filter.save(&fs);
  auto full = fs.files[CFG_FILE];
  ASSERT_GT(full.size(), (size_t)8);
  const size_t HDR = 7, REC = FILTER_RULE_V7_BYTES, CHAN = FILTER_CHAN_PERSIST_BYTES;

  for (size_t len = 0; len < full.size(); len++) {
    NativeFS cut;
    cut.files[CFG_FILE] = std::vector<uint8_t>(full.begin(), full.begin() + len);
    FilterRules restored;
    restored.begin(&cut);   // must not crash

    // only whole records may appear, and only as a prefix of what was written
    size_t want_rules = (len >= HDR + REC) ? 1 : 0;
    size_t want_chans = (len > HDR + REC) ? std::min<size_t>((len - HDR - REC) / CHAN, 2) : 0;
    EXPECT_EQ(restored.getNumRules(), want_rules) << "truncated at " << len;
    EXPECT_EQ(restored.getNumChannels(), want_chans) << "truncated at " << len;

    // an adopted record is a whole record, not a plausible-looking prefix
    if (want_rules) {
      const FilterRule* r = restored.getRule(0);
      EXPECT_EQ(r->prob, 50) << "truncated at " << len;
      EXPECT_EQ(r->hops.lo, 1) << "truncated at " << len;
      EXPECT_EQ(r->path.count, 2) << "truncated at " << len;
    }
  }

  // the full blob still loads intact
  FilterRules restored;
  restored.begin(&fs);
  EXPECT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getNumChannels(), 2);   // Public + #x
  EXPECT_EQ(restored.getAdvertRatelimit(), 5);
}

// ---------------------------------------------------------------- lazy save

TEST_F(FilterTest, LazySaveAfterDelay) {
  filter.addRule();          // marks dirty at t=0
  filter.loop(&fs);          // t=0: delay not elapsed
  EXPECT_FALSE(fs.exists(CFG_FILE));

  g_mock_millis = CFG_SAVE_DELAY_MS;
  filter.loop(&fs);
  EXPECT_TRUE(fs.exists(CFG_FILE));
}

TEST_F(FilterTest, LoopSavesOnceWhenClean) {
  filter.addRule();
  g_mock_millis = CFG_SAVE_DELAY_MS;
  filter.loop(&fs);
  auto saved = fs.files[CFG_FILE];

  // mutate the saved copy so a second write would be detectable
  filter.getRule(0)->hits = 99;
  g_mock_millis = CFG_SAVE_DELAY_MS * 2;
  filter.loop(&fs);          // not dirty: no save
  EXPECT_EQ(fs.files[CFG_FILE], saved);
}

// ============================================================
// UNIT TESTS: match probability (prob=)
// ============================================================

// Native tests for the per-rule match probability: parse validation, the
// deterministic content-derived roll (same packet -> same verdict, no global
// RNG), fall-through on a failed roll, and the one-roll-per-decision stash
// contract on the content path.

#include <gtest/gtest.h>

#include <string>

#include "FilterTestHelpers.h"
#include <SHA256.h>        // mockShaFinalizeCount(): packet-hash cost probe

static const uint8_t PROB_KEY[4] = { 0x11, 0x22, 0x33, 0x44 };

// distinct packets: same shape, varying first payload byte (the packet hash
// covers the payload, so each i rolls independently)
static mesh::Packet probAdvert(int i) {
  mesh::Packet p = makeAdvert(PROB_KEY);
  p.payload[0] = (uint8_t)i;   // not one of the advert-limiter key offsets
  return p;
}

// A rule that cannot fail the roll must not pay for a packet hash: the hash is
// computed by Packet::calculatePacketHash(), so the mock SHA's finalize counter
// is the observable cost.
TEST_F(FilterTest, ProbUnsetRuleDoesNotHashThePacket) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  auto pkt = probAdvert(7);

  mockShaFinalizeCount() = 0;
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);   // matched and dropped
  EXPECT_EQ(mockShaFinalizeCount(), 0u);

  // a rule that always passes the gate is still free
  filter.clearRules();
  ASSERT_EQ(cli(filter, "add type=advert prob=100"), "OK - rule 0 added");
  mockShaFinalizeCount() = 0;
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(mockShaFinalizeCount(), 0u);
}

TEST_F(FilterTest, ProbSetRuleHashesOncePerScan) {
  // several nontrivial prob rules over one scan still share a single hash
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(cli(filter, "add type=advert prob=1"), "OK - rule " + std::to_string(i) + " added");
  }
  auto pkt = probAdvert(3);

  mockShaFinalizeCount() = 0;
  ASSERT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
  for (int i = 0; i < 3; i++) EXPECT_EQ(filter.getRule(i)->hits, 0u);
  EXPECT_EQ(mockShaFinalizeCount(), 1u);   // exactly one: shared across the scan
}

TEST_F(FilterTest, ProbParseRejectsInvalid) {
  EXPECT_EQ(cli(filter, "add prob=0").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "add prob=101").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "add prob=abc").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "add prob=").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "add prob=5x").substr(0, 5), "Err -");   // full token required
  EXPECT_EQ(filter.getNumRules(), 0);   // no half-added rules
}

TEST_F(FilterTest, ProbShownInGetAndPersists) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=advert prob=50");
  EXPECT_EQ(cli(filter, "get 0").find(" prob="), std::string::npos);
  EXPECT_NE(cli(filter, "get 1").find(" prob=50"), std::string::npos);

  // prob lands in the persisted record, so two otherwise-identical rules' saved
  // bytes differ (the header is 7 bytes, each v7 record FILTER_RULE_V7_BYTES)
  filter.save(&fs);
  const std::vector<uint8_t>& cfg = fs.files[CFG_FILE];
  ASSERT_GE(cfg.size(), (size_t)(7 + 2 * FILTER_RULE_V7_BYTES));
  EXPECT_NE(memcmp(&cfg[7], &cfg[7 + FILTER_RULE_V7_BYTES], FILTER_RULE_V7_BYTES), 0);
}

TEST_F(FilterTest, ProbPersistsRoundtrip) {
  expectOk(filter, "add type=advert prob=75");
  filter.save(&fs);
  std::vector<uint8_t> saved = fs.files[CFG_FILE];

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->prob, 75);
  // re-saving what loaded reproduces the exact bytes (padding included):
  // round-tripping the record normalizes nothing
  restored.save(&fs);
  EXPECT_EQ(fs.files[CFG_FILE], saved);
}

TEST_F(FilterTest, ProbAlwaysDecides) {
  expectOk(filter, "add type=advert prob=100");
  for (int i = 0; i < 10; i++) {
    mesh::Packet adv = probAdvert(i);
    EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);
  }
  EXPECT_EQ(filter.getRule(0)->hits, 10u);
}

TEST_F(FilterTest, ProbRollStablePerPacket) {
  // no global RNG: the same packet always gets the same verdict from the
  // same rule, even across repeated scans (stash re-scan idempotence)
  expectOk(filter, "add type=advert action=forward prob=50");
  for (int i = 0; i < 50; i++) {
    mesh::Packet adv = probAdvert(i);
    uint8_t v1 = filter.checkPacket(&adv, 0, nullptr);
    uint8_t v2 = filter.checkPacket(&adv, 0, nullptr);
    EXPECT_EQ(v1, v2) << "packet " << i;
  }
}

TEST_F(FilterTest, ProbRollDistribution) {
  expectOk(filter, "add type=advert prob=50");
  int drops = 0;
  for (int i = 0; i < 200; i++) {
    mesh::Packet adv = probAdvert(i);
    if (filter.checkPacket(&adv, 0, nullptr) == FILTER_ACT_DROP) drops++;
  }
  EXPECT_GE(drops, 80);   // ~100 expected; wide bounds keep the test deterministic
  EXPECT_LE(drops, 120);
  EXPECT_EQ(filter.getRule(0)->hits, (uint32_t)drops);   // hits count decisions
}

TEST_F(FilterTest, ProbFailFallsThroughToLaterRule) {
  expectOk(filter, "add type=advert prob=1");   // almost never decides
  expectOk(filter, "add type=advert");          // unconditional fallback drop
  for (int i = 0; i < 200; i++) {
    mesh::Packet adv = probAdvert(i);
    EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);   // either way
  }
  EXPECT_LE(filter.getRule(0)->hits, 20u);    // dosed rule decides rarely
  EXPECT_GE(filter.getRule(1)->hits, 180u);   // fallback decides the rest
}

TEST_F(FilterTest, ProbContentPathRollsOnce) {
  expectOk(filter, "chan add #t");
  expectOk(filter, "add chan=#t prob=50");
  int b_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#t") == 0) { b_idx = i; break; }
  }
  ASSERT_GE(b_idx, 0);

  mesh::Packet pkt;
  uint8_t v = filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, b_idx),
                                  nullptr, 0, nullptr);
  // the stashed verdict is final: checkPacket consumes it without re-rolling
  // or double-counting, whatever the roll said
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), v);
  EXPECT_LE(filter.getRule(0)->hits, 1u);
}

// ============================================================
// UNIT TESTS: per-rule throttle (rate gate)
// ============================================================

// Native tests for the per-rule throttle= rate gate: the within-budget pass /
// over-rate decision boundary, window stamping (drops don't extend it),
// fall-through like a failed prob roll, per-rule budgets, the fixed order with
// prob, shadow (forward) mode, the packet path and its advert-limiter
// interplay, and millis() wrap safety. Time is injected via g_mock_millis
// (content path) and the now_millis parameter (packet path).

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

static constexpr uint32_t THROTTLE_AIR = 250;   // est_air_ms for drop billing

// run checkContent() on a "<sender>: <text>" group-text packet delivered on
// channel `name`, at injected millis() time `now_ms`. The message timestamp is
// stamped into the hash-covered packet payload so each message is a distinct
// packet (the packet hash — MAX_HASH_SIZE bytes — mixes the payload's start)
static uint8_t throttleMsg(FilterRules& filter, mesh::Packet& pkt, const char* name,
                           const char* sender, const char* text, uint32_t now_ms,
                           uint32_t est_air_ms = 0, uint32_t ts = 12345) {
  auto payload = makeGroupText(sender, text);
  pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  memcpy(pkt.payload, payload.data, payload.len);
  memcpy(pkt.payload, &ts, 4);
  int ci = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, name) == 0) { ci = i; break; }
  }
  EXPECT_GE(ci, 0) << name;
  g_mock_millis = now_ms;
  return filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, ci),
                             payload.data, payload.len, nullptr, est_air_ms);
}

TEST_F(FilterTest, ThrottlePassesWithinBudgetAndFiresOverRate) {
  // the headline case: Bob on #test at most one per minute
  ASSERT_EQ(cli(filter, "add chan=#test sender=\"^bob\" throttle=60"), "OK - rule 0 added");
  FilterRule* r = filter.getRule(0);
  mesh::Packet pkt;

  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "hi", 0, THROTTLE_AIR), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->throttle_pass, 1u);
  EXPECT_EQ(r->hits, 0u);

  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "hi 2", 20000, THROTTLE_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "hi 3", 59999, THROTTLE_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(r->hits, 2u);
  EXPECT_EQ(r->air_ms, 2 * THROTTLE_AIR);   // excess drops bill airtime as usual
  EXPECT_EQ(r->throttle_pass, 1u);

  // at >= N seconds it is the next pass
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "hi 4", 60000, THROTTLE_AIR), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->throttle_pass, 2u);
  EXPECT_EQ(r->hits, 2u);
  EXPECT_EQ(r->air_ms, 2 * THROTTLE_AIR);
  EXPECT_EQ(filter.getAirSavedMs(), 2 * THROTTLE_AIR);
}

TEST_F(FilterTest, ThrottleDropsDoNotExtendWindow) {
  // sustained 1/min under a flood: over-rate firings never restart the clock
  expectOk(filter, "add chan=#test sender=^bob throttle=60");
  FilterRule* r = filter.getRule(0);
  mesh::Packet pkt;
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m0", 0), FILTER_ACT_ALLOW);
  for (uint32_t t = 1000; t < 60000; t += 1000) {
    EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "mf", t), FILTER_ACT_DROP) << t;
  }
  EXPECT_EQ(r->throttle_pass, 1u);
  EXPECT_EQ(r->hits, 59u);
  // the window ran from the PASS, not the last drop: exactly 60 s is the next
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m60", 60000), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->throttle_pass, 2u);
}

TEST_F(FilterTest, ThrottleFirstMatchAlwaysPasses) {
  // nothing stamped yet: the very first match is the free pass
  expectOk(filter, "add type=advert throttle=60");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 1u);
  EXPECT_TRUE(filter.getRule(0)->throttle_seen);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, ThrottleStateTravelsOnMoveAndDel) {
  // rate state lives in the rule struct, so it rides the memmove like hits
  FilterRule* a = filter.addRule();
  FilterRule* b = filter.addRule();
  a->throttle = 30; a->throttle_pass = 5; a->throttle_seen = true; a->throttle_last_ms = 123;
  b->throttle = 90; b->throttle_pass = 7; b->throttle_seen = false; b->throttle_last_ms = 456;

  filter.moveRule(0, 1);
  EXPECT_EQ(filter.getRule(1)->throttle, 30);
  EXPECT_EQ(filter.getRule(1)->throttle_pass, 5u);
  EXPECT_TRUE(filter.getRule(1)->throttle_seen);
  EXPECT_EQ(filter.getRule(1)->throttle_last_ms, 123u);

  filter.delRule(1);   // delete the moved rule: b slides into slot 0
  EXPECT_EQ(filter.getRule(0)->throttle, 90);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 7u);
  EXPECT_FALSE(filter.getRule(0)->throttle_seen);
  EXPECT_EQ(filter.getRule(0)->throttle_last_ms, 456u);
}

TEST_F(FilterTest, ThrottleFallsThroughToLaterRules) {
  // within budget the packet slips past the rule — later rules still judge it
  expectOk(filter, "add chan=#test sender=^bob throttle=60");   // rule 0
  expectOk(filter, "add chan=#test");                          // rule 1: blanket drop
  mesh::Packet pkt;
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m0", 0), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);      // stepped aside
  EXPECT_EQ(filter.getRule(1)->hits, 1u);      // the later drop caught the pass
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 1u);

  // over rate: the throttle rule decides first (first match wins)
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m1", 1000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, ThrottleBudgetIsPerRule) {
  // two throttle rules over one stream meter independently
  expectOk(filter, "add sender=^alice throttle=60");
  expectOk(filter, "add sender=^bob throttle=60");
  mesh::Packet pkt;

  EXPECT_EQ(throttleMsg(filter, pkt, "Public", "alice", "m", 0), FILTER_ACT_ALLOW);
  EXPECT_EQ(throttleMsg(filter, pkt, "Public", "bob", "m", 1000), FILTER_ACT_ALLOW);   // bob's own free pass
  EXPECT_EQ(throttleMsg(filter, pkt, "Public", "alice", "m", 2000), FILTER_ACT_DROP);
  EXPECT_EQ(throttleMsg(filter, pkt, "Public", "bob", "m", 3000), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 1u);
  EXPECT_EQ(filter.getRule(1)->throttle_pass, 1u);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, ThrottleWithProbProbGatesFirst) {
  // prob filters what the rule sees; throttle meters what it sees: a failed
  // roll never touches the budget (fixed order: probDecides() runs first)
  ASSERT_EQ(cli(filter, "add chan=#test sender=^bob throttle=60 prob=50"), "OK - rule 0 added");
  FilterRule* r = filter.getRule(0);

  // roll oracle: force the gate to decide (over rate) so the verdict is the
  // roll alone — drop = roll passed, allow = roll failed. Poking the RAM-only
  // gate state does not change the deterministic per-packet roll.
  int fail_ts = -1, pass_ts = -1;
  for (uint32_t ts = 1; (fail_ts < 0 || pass_ts < 0) && ts < 1000; ts++) {
    mesh::Packet pkt;
    r->throttle_seen = true;
    r->throttle_last_ms = 0;   // every probe is over rate -> the rule decides
    if (throttleMsg(filter, pkt, "#test", "bob", "probe", 1000, 0, ts) == FILTER_ACT_DROP) {
      if (pass_ts < 0) pass_ts = (int)ts;
    } else if (fail_ts < 0) {
      fail_ts = (int)ts;
    }
  }
  ASSERT_GE(fail_ts, 0);
  ASSERT_GE(pass_ts, 0);

  // fresh gate state and counters
  r->throttle_seen = false;
  r->throttle_last_ms = 0;
  r->throttle_pass = 0;
  r->hits = 0;
  r->air_ms = 0;
  mesh::Packet pkt;

  // the failed-roll packet slips past WITHOUT spending the budget ...
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "probe", 0, 0, (uint32_t)fail_ts), FILTER_ACT_ALLOW);
  EXPECT_FALSE(r->throttle_seen);   // order is fixed: prob first, gate untouched
  EXPECT_EQ(r->throttle_pass, 0u);

  // ... so the first roll-passed packet still gets the free pass
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "probe", 1000, 0, (uint32_t)pass_ts), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->throttle_pass, 1u);

  // another failed roll inside the window: still just a slip-past
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "probe", 2000, 0, (uint32_t)fail_ts), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->throttle_pass, 1u);

  // a roll-passed packet inside the window is over rate: the rule decides
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "probe", 3000, 0, (uint32_t)pass_ts), FILTER_ACT_DROP);
  EXPECT_EQ(r->hits, 1u);
  EXPECT_EQ(r->throttle_pass, 1u);
}

TEST_F(FilterTest, ThrottleForwardShadowCountsExcess) {
  // shadow mode: a forward probe counts exactly the excess a drop would catch
  expectOk(filter, "add chan=#test sender=^bob action=forward throttle=60");
  FilterRule* r = filter.getRule(0);
  mesh::Packet pkt;
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m0", 0), FILTER_ACT_ALLOW);   // in budget: slips past
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m1", 1000), FILTER_ACT_FORWARD);
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m2", 2000), FILTER_ACT_FORWARD);
  EXPECT_EQ(throttleMsg(filter, pkt, "#test", "bob", "m3", 61000), FILTER_ACT_ALLOW);
  EXPECT_EQ(r->hits, 2u);            // hits == the excess (a drop twin would drop these)
  EXPECT_EQ(r->throttle_pass, 2u);
  EXPECT_EQ(r->air_ms, 0u);          // forward bills nothing
}

TEST_F(FilterTest, ThrottleWrapAround) {
  // The throttle window must use elapsed time across the millis() wrap.
  expectOk(filter, "add type=advert throttle=30");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);

  uint32_t t0 = 0xFFFFFFF0u;   // just before the 32-bit millis() wrap
  EXPECT_EQ(filter.checkPacket(&pkt, t0, nullptr), FILTER_ACT_ALLOW);   // free pass

  // 16.016 s later, across the wrap: still inside the 30 s window.
  EXPECT_EQ(filter.checkPacket(&pkt, 16000, nullptr), FILTER_ACT_DROP);

  // ~30 s of REAL time later (also after the wrap): now it is the one that slips
  EXPECT_EQ(filter.checkPacket(&pkt, 46000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 2u);
}

// Advance the filter's monotonic clock by `total_ms`, the way a real loop would.
// uptimeMillis() folds one 32-bit wrap at a time, so an idle period longer than
// that only counts correctly if the loop kept ticking through it — which in
// firmware it does, since FilterRules::loop() runs unconditionally. A single jump
// of more than one wrap is not representable and must not be asked for.
static uint32_t advanceFilterClock(FilterRules& filter, uint32_t from, uint64_t total_ms) {
  const uint64_t STEP = 0xF0000000ULL;   // ~15.6 days, comfortably under one wrap
  uint32_t t = from;
  uint64_t done = 0;
  while (done + STEP <= total_ms) {
    t += (uint32_t)STEP;
    filter.uptimeMillis(t);
    done += STEP;
  }
  t += (uint32_t)(total_ms - done);
  filter.uptimeMillis(t);
  return t;
}

TEST_F(FilterTest, LongIdleBeyondOneMillisWrapIsStillTimedCorrectly) {
  // The case a 32-bit clock cannot express at all: a rule dormant for longer than
  // one full millis cycle. Unsigned subtraction read 49.7 days + 1 s as 1 s, so
  // the returning packet was wrongly rate-limited; the 64-bit accumulator sees the
  // real elapsed time and lets the window lapse.
  expectOk(filter, "add type=advert throttle=60");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);

  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);   // free pass, stamps

  const uint64_t fifty_days = 50ULL * 24 * 3600 * 1000ULL;
  uint32_t t = advanceFilterClock(filter, 0, fifty_days);
  EXPECT_EQ(filter.checkPacket(&pkt, t + 1000, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 2u);   // the window genuinely lapsed

  // and the limiter agrees: an origin last relayed 50 days ago is not suppressed.
  // The clock advances monotonically throughout, as millis() does.
  filter.clearRules();   // the limiter is a separate concern from the throttle above
  filter.setAdvertRatelimit(48);
  t += 2000;   // continue from where the clock is
  uint8_t key[4] = { 0xA1, 0xA2, 0xA3, 0xA4 };
  auto advert = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, advert, t), FILTER_ACT_ALLOW);

  t = advanceFilterClock(filter, t, fifty_days);   // 50 days of uptime, ticked
  auto later = makeAdvert(key);
  later.transport_codes[0] = 3;
  EXPECT_EQ(forwardPacket(filter, later, t), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);

  // ... while inside the window it still suppresses, wrap or no wrap
  auto soon = makeAdvert(key);
  soon.transport_codes[0] = 4;
  EXPECT_EQ(forwardPacket(filter, soon, t + 1000), FILTER_ACT_DROP);
}

// The content phase must read the same monotonic clock as the packet phase: a
// raw millis() reading compares as a 32-bit wrap, so two messages 32 ms apart
// would look 49.7 days apart and the throttled rule would hand out a free pass.
TEST_F(FilterTest, ContentThrottleTimesRealElapsedTimeAcrossTheWrap) {
  expectOk(filter, "add text=hello throttle=60");
  auto body = makeGroupText("Alice", "hello");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, body.len);
  auto chan = channelFromStore(filter, 0);

  g_mock_millis = 0xfffffff0u;   // just before the 32-bit millis() wrap
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_ALLOW);   // free pass

  g_mock_millis = 16;   // 32 ms later, across the wrap: the window is not spent
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(0)->throttle_pass, 1u);
}

// checkContent() evaluates packet-level rules too, so one rule's window can be
// stamped by either phase. Across a wrap the two phases must still agree on how
// much real time has passed.
TEST_F(FilterTest, ThrottleWindowIsSharedByBothPhases) {
  expectOk(filter, "add throttle=60");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  auto body = makeGroupText("Alice", "hello");
  auto chan = channelFromStore(filter, 0);

  g_mock_millis = 0xfffffff0u;
  ASSERT_EQ(filter.checkPacket(&pkt, g_mock_millis, nullptr), FILTER_ACT_ALLOW);   // free pass
  g_mock_millis = 16;                    // 32 ms later, across the wrap
  filter.uptimeMillis(g_mock_millis);    // the loop keeps the clock moving

  // the content phase sees the window the packet phase started: 32 ms of real
  // time has passed, so the rule still decides
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, body.data,
                                body.len, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
}

TEST_F(FilterTest, ThrottleOnPacketRulesViaCheckPacket) {
  // packet-level rules meter on the checkPacket path, and interleave with the
  // advert rate limiter: a rule drop pre-empts it, a fall-through still hits it
  expectOk(filter, "add type=advert throttle=10");
  expectOk(filter, "ratelimit advert 1");
  uint8_t key[4] = { 0x31, 0x32, 0x33, 0x34 };

  auto a1 = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, a1, 0), FILTER_ACT_ALLOW);   // free pass + first sighting
  EXPECT_EQ(filter.getAdvertCacheCount(), 1);

  auto a2 = makeAdvert(key);
  a2.payload[0] = 0x99;
  EXPECT_EQ(forwardPacket(filter, a2, 5000), FILTER_ACT_DROP);   // over rate: rule decides, limiter not reached
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);

  auto a3 = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, a3, 10000), FILTER_ACT_DROP);  // in budget: slips past, limiter drops the repeat
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
}

// ============================================================
// UNIT TESTS: saved-airtime telemetry (air)
// ============================================================

#include "../../examples/simple_repeater/CliUtil.h"

// Native tests for the airtime counter: DROP decisions bill the caller-
// supplied estimated time-on-air, forward/allow verdicts and limiter passes
// do not, and the counters are RAM-only.

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

static const uint8_t AIR_KEY[4] = { 0x55, 0x66, 0x77, 0x88 };
static constexpr uint32_t EST_AIR = 337;   // a plausible advert airtime, ms

TEST_F(FilterTest, AirSavedBillsRuleDrops) {
  expectOk(filter, "add type=advert");
  mesh::Packet adv = makeAdvert(AIR_KEY);
  ASSERT_EQ(filter.checkPacket(&adv, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAirSavedMs(), EST_AIR);
  EXPECT_EQ(filter.getRule(0)->air_ms, EST_AIR);

  mesh::Packet adv2 = makeAdvert(AIR_KEY);
  adv2.payload[0] = 0x99;   // distinct packet, still matches the rule
  ASSERT_EQ(filter.checkPacket(&adv2, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAirSavedMs(), 2 * EST_AIR);
  EXPECT_EQ(filter.getRule(0)->air_ms, 2 * EST_AIR);
}

TEST_F(FilterTest, AirSavedBillsContentDrops) {
  expectOk(filter, "chan add #t");
  expectOk(filter, "add chan=#t");
  int ch_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#t") == 0) { ch_idx = i; break; }
  }
  ASSERT_GE(ch_idx, 0);

  mesh::Packet pkt;
  ASSERT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, ch_idx),
                                nullptr, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAirSavedMs(), EST_AIR);
  EXPECT_EQ(filter.getRule(0)->air_ms, EST_AIR);
  // the stashed drop is consumed by checkPacket without billing again
  ASSERT_EQ(filter.checkPacket(&pkt, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAirSavedMs(), EST_AIR);
}

TEST_F(FilterTest, AirSavedNotBilledForForwardAllowLimiterPass) {
  expectOk(filter, "add type=advert action=forward");
  mesh::Packet adv = makeAdvert(AIR_KEY);
  ASSERT_EQ(filter.checkPacket(&adv, 0, nullptr, EST_AIR), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getAirSavedMs(), 0u);
  EXPECT_EQ(filter.getRule(0)->air_ms, 0u);

  filter.clearRules();
  mesh::Packet pass = makeAdvert(AIR_KEY);   // no rule: allow, no limiter (off)
  ASSERT_EQ(filter.checkPacket(&pass, 0, nullptr, EST_AIR), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAirSavedMs(), 0u);

  // limiter drop: first sighting passes unbilled, the repeat within the
  // window is dropped and billed (no rule attribution)
  expectOk(filter, "ratelimit advert 1");
  mesh::Packet first = makeAdvert(AIR_KEY);
  ASSERT_EQ(forwardPacket(filter, first, 0, nullptr, EST_AIR), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAirSavedMs(), 0u);
  mesh::Packet again = makeAdvert(AIR_KEY);
  ASSERT_EQ(forwardPacket(filter, again, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getAirSavedMs(), EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 4 * EST_AIR);
  EXPECT_EQ(filter.getAirSavedPercent(), 25u);

  // once the longest window has passed the same origin passes unbilled
  mesh::Packet expired = makeAdvert(AIR_KEY);
  ASSERT_EQ(filter.checkPacket(&expired, 73UL * 60000, nullptr, EST_AIR), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getAirSavedMs(), EST_AIR);
}

TEST_F(FilterTest, AirSavedRamOnly) {
  expectOk(filter, "add type=advert");
  mesh::Packet adv = makeAdvert(AIR_KEY);
  ASSERT_EQ(filter.checkPacket(&adv, 0, nullptr, EST_AIR), FILTER_ACT_DROP);
  ASSERT_EQ(filter.getAirSavedMs(), EST_AIR);

  filter.resetStats();
  EXPECT_EQ(filter.getAirSavedMs(), 0u);
  EXPECT_EQ(filter.getRule(0)->air_ms, 0u);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);

  filter.save(&fs);   // reboot-sim: reload never restores stats
  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getAirSavedMs(), 0u);
  EXPECT_EQ(restored.getAirEvaluatedMs(), 0u);
  EXPECT_EQ(restored.getAirSavedPercent(), 0u);
  EXPECT_EQ(restored.getRule(0)->air_ms, 0u);
}

TEST_F(FilterTest, AirSavedPercentageWeightsAirtimeAndRounds) {
  EXPECT_EQ(filter.getAirSavedPercent(), 0u);
  EXPECT_NE(cli(filter, "stats").find("air:0s:0%;"), std::string::npos);
  mesh::Packet adv = makeAdvert(AIR_KEY);
  filter.checkPacket(&adv, 0, nullptr, 1800);
  EXPECT_EQ(filter.getAirSavedPercent(), 0u);
  expectOk(filter, "add type=advert");
  filter.checkPacket(&adv, 0, nullptr, 1000);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 2800u);
  EXPECT_EQ(filter.getAirSavedPercent(), 36u);
  EXPECT_NE(cli(filter, "stats").find("air:1s:36%;"), std::string::npos);
  filter.checkPacket(&adv, 0, nullptr, 0);
  EXPECT_EQ(filter.getAirSavedPercent(), 36u);
  filter.setEnabled(false);
  filter.checkPacket(&adv, 0, nullptr, 1000);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 2800u);
  filter.resetStats();
  EXPECT_EQ(filter.getAirEvaluatedMs(), 0u);
  EXPECT_EQ(filter.getAirSavedPercent(), 0u);
}

TEST_F(FilterTest, AirSavedPercentageUsesWideCounters) {
  mesh::Packet adv = makeAdvert(AIR_KEY);
  filter.checkPacket(&adv, 0, nullptr, UINT32_MAX);
  expectOk(filter, "add type=advert");
  filter.checkPacket(&adv, 0, nullptr, UINT32_MAX);
  filter.checkPacket(&adv, 0, nullptr, UINT32_MAX);
  EXPECT_EQ(filter.getAirSavedMs(), uint64_t(UINT32_MAX) * 2);
  EXPECT_EQ(filter.getAirEvaluatedMs(), uint64_t(UINT32_MAX) * 3);
  EXPECT_EQ(filter.getRule(0)->air_ms, uint64_t(UINT32_MAX) * 2);
  EXPECT_EQ(filter.getAirSavedPercent(), 67u);
  EXPECT_NE(cli(filter, "stats").find("air:8589934s:67%;"), std::string::npos);
  EXPECT_NE(cli(filter, "get 0").find("air=8589934s"), std::string::npos);
}

TEST_F(FilterTest, AirSavedPercentageCountsContentOnce) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT);
  mesh::GroupChannel channel = {};
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 0u);
  filter.checkPacket(&pkt, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), EST_AIR);
  expectOk(filter, "add action=forward");
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  filter.checkPacket(&pkt, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 2 * EST_AIR);
  filter.clearRules();
  expectOk(filter, "add");
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 3 * EST_AIR);
  filter.checkPacket(&pkt, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 3 * EST_AIR);
  EXPECT_EQ(filter.getAirSavedPercent(), 33u);
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  filter.resetStats();
  filter.checkPacket(&pkt, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 0u);
}

TEST_F(FilterTest, AirSavedPercentageIgnoresStaleContentVerdicts) {
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 1);
  mesh::GroupChannel channel = {};
  expectOk(filter, "add");
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  pkt.payload[0] ^= 1;   // same buffer, different content
  filter.checkPacket(&pkt, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 2 * EST_AIR);
  filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channel, nullptr, 0, nullptr, EST_AIR);
  auto other = pkt;   // same content, different buffer
  filter.checkPacket(&other, 0, nullptr, EST_AIR);
  EXPECT_EQ(filter.getAirEvaluatedMs(), 4 * EST_AIR);
  EXPECT_EQ(filter.getAirSavedPercent(), 100u);
}

TEST_F(FilterTest, AirSavedPercentageSummarySurvivesHitTruncation) {
  for (int i = 0; i < FILTER_MAX_RULES; i++) expectOk(filter, "add");
  mesh::Packet adv = makeAdvert(AIR_KEY);
  filter.checkPacket(&adv, 0, nullptr, UINT32_MAX);
  filter.checkPacket(&adv, 0, nullptr, UINT32_MAX);
  for (int i = 0; i < filter.getNumRules(); i++) filter.getRule(i)->hits = UINT32_MAX;
  char reply[CLI_REPLY_MAX + 1] = {};
  reply[CLI_REPLY_MAX] = '!';
  filterCLI(filter, "stats", reply, nullptr);
  EXPECT_EQ(reply[CLI_REPLY_MAX], '!');
  EXPECT_LT(strlen(reply), size_t(CLI_REPLY_MAX));
  EXPECT_NE(std::string(reply).find("air:8589934s:100%; hits:"), std::string::npos);
}

TEST_F(FilterTest, AirSavedShownInCli) {
  expectOk(filter, "add type=advert");
  mesh::Packet adv = makeAdvert(AIR_KEY);
  filter.checkPacket(&adv, 0, nullptr, 1337);
  EXPECT_NE(cli(filter, "stats").find(" air:1s:100%;"), std::string::npos);
  EXPECT_NE(cli(filter, "get 0").find(" air=1s"), std::string::npos);
}

// ============================================================
// UNIT TESTS: filter CLI surface
// ============================================================

// Native tests for the `filter` CLI surface: add parsing, channel store
// commands, rule bookkeeping, ratelimit commands, status/stats output.

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// ---------------------------------------------------------------- status / on / off

TEST_F(FilterTest, StatusLineFormat) {
  EXPECT_EQ(cli(filter, ""), "on; rules 0/32; chans 1/32; ratelimit advert 0h; cache 0; limiter 0; aborted 0");
}

TEST_F(FilterTest, OnOffTogglesAndKeepsConfig) {
  ASSERT_EQ(cli(filter, "add type=advert"), "OK - rule 0 added");
  EXPECT_EQ(cli(filter, "off"), "OK - filter off");
  EXPECT_FALSE(filter.isEnabled());
  EXPECT_EQ(cli(filter, "on"), "OK - filter on");
  EXPECT_TRUE(filter.isEnabled());
  EXPECT_EQ(filter.getNumRules(), 1);   // config kept
}

TEST_F(FilterTest, RulesOffPreservesMixAndEnableAllEnablesEverything) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=txt");
  expectOk(filter, "add type=data");
  ASSERT_EQ(cli(filter, "disable 1"), "OK - rule 1 disabled");

  // off disables every rule at once and keeps each rule's own flag, so on
  // brings back the exact mix that was there before.
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  EXPECT_FALSE(filter.isEnabled());
  EXPECT_TRUE(filter.getRule(0)->enabled);
  EXPECT_FALSE(filter.getRule(1)->enabled);
  EXPECT_TRUE(filter.getRule(2)->enabled);
  ASSERT_EQ(cli(filter, "on"), "OK - filter on");
  EXPECT_TRUE(filter.getRule(0)->enabled);
  EXPECT_FALSE(filter.getRule(1)->enabled);
  EXPECT_TRUE(filter.getRule(2)->enabled);

  // enable all turns every rule on, including while the switch is off, and
  // the change persists like any other rule edit.
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  ASSERT_EQ(cli(filter, "enable all"), "OK - all rules enabled");
  EXPECT_TRUE(filter.isEnabled());
  EXPECT_TRUE(filter.getRule(0)->enabled);
  EXPECT_TRUE(filter.getRule(1)->enabled);
  EXPECT_TRUE(filter.getRule(2)->enabled);
  filter.save(&fs);
  FilterRules restored;
  restored.begin(&fs);
  EXPECT_TRUE(restored.isEnabled());
  ASSERT_EQ(restored.getNumRules(), 3);
  EXPECT_TRUE(restored.getRule(1)->enabled);

  // rejected forms change nothing: off stays a one-word switch, and a junk
  // tail is refused before anything is enabled.
  EXPECT_EQ(cli(filter, "disable all"), "Err - usage");
  EXPECT_EQ(cli(filter, "enable all junk"), "Err - usage");
  EXPECT_TRUE(filter.getRule(0)->enabled);
  EXPECT_TRUE(filter.getRule(1)->enabled);
  EXPECT_TRUE(filter.getRule(2)->enabled);
}

TEST_F(FilterTest, NeedsAirtimeFollowsEachSubfeature) {
  filter.setEnabled(false);   // spam off, deadpair off and the limiter at 0h
  EXPECT_FALSE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "spam shadow"), "OK - spam shadow");
  EXPECT_TRUE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "spam off"), "OK - spam off");
  EXPECT_FALSE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "deadpair on"), "OK - deadpair on");
  EXPECT_TRUE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "deadpair off"), "OK - deadpair off");
  EXPECT_FALSE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "ratelimit advert 48"), "OK - advert ratelimit 48h");
  EXPECT_TRUE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "ratelimit advert 0"), "OK - advert ratelimit 0h");
  EXPECT_FALSE(filter.needsAirtime());
  ASSERT_EQ(cli(filter, "on"), "OK - filter on");
  EXPECT_TRUE(filter.needsAirtime());
}

TEST_F(FilterTest, UnknownSubcommandPrintsUsage) {
  EXPECT_EQ(cli(filter, "bogus"),
            "Err - usage");
}

// ---------------------------------------------------------------- filter add: valid parsing

TEST_F(FilterTest, AddTypePredicate) {
  ASSERT_EQ(cli(filter, "add type=advert,txt,data"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->type_mask,
            FILTER_TYPE_ADVERT | FILTER_TYPE_GRP_TXT | FILTER_TYPE_GRP_DATA);
}

TEST_F(FilterTest, AddTypePredicateNewPayloadTypes) {
  ASSERT_EQ(cli(filter, "add type=req,anonreq"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->type_mask, FILTER_TYPE_REQ | FILTER_TYPE_ANON_REQ);
  expectOk(filter, "add type=msg");
  EXPECT_EQ(filter.getRule(1)->type_mask, FILTER_TYPE_TXT_MSG);
  std::string g = cli(filter, "get 1");
  EXPECT_NE(g.find(" type=msg"), std::string::npos);
}

// The original three names render first, in their historical order and
// position, so replies for rules written before payload-type expansion stay
// byte-identical; the newer names follow in payload-type order.
TEST_F(FilterTest, TypeRenderOrderKeepsOldNamesFirst) {
  expectOk(filter, "add type=advert,txt,data");
  EXPECT_NE(cli(filter, "get 0").find(" type=advert,txt,data"), std::string::npos);
  expectOk(filter, "add type=data,anonreq,advert,req");
  EXPECT_NE(cli(filter, "get 1").find(" type=advert,data,req,anonreq"), std::string::npos);
}

// A repeated list key REPLACES the earlier value (as every scalar key already
// did); alternatives inside one value still OR.
TEST_F(FilterTest, RepeatedListPredicateReplaces) {
  ASSERT_EQ(cli(filter, "add type=advert,txt type=txt"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->type_mask, FILTER_TYPE_GRP_TXT);

  ASSERT_EQ(cli(filter, "add hsize=1,2,3 hsize=4"), "OK - rule 1 added");
  EXPECT_EQ(filter.getRule(1)->hash_size_mask, 1 << 3);

  // 'any' is the wildcard and wins even beside named types, in one value or
  // as a later replacement
  ASSERT_EQ(cli(filter, "add type=advert,any"), "OK - rule 2 added");
  EXPECT_EQ(filter.getRule(2)->type_mask, 0);
  ASSERT_EQ(cli(filter, "add type=advert type=any"), "OK - rule 3 added");
  EXPECT_EQ(filter.getRule(3)->type_mask, 0);
  // ... and a following named type replaces the wildcard again
  ASSERT_EQ(cli(filter, "add type=any type=data"), "OK - rule 4 added");
  EXPECT_EQ(filter.getRule(4)->type_mask, FILTER_TYPE_GRP_DATA);

  // unknown and empty elements are still refused, and leave nothing behind
  EXPECT_EQ(cli(filter, "add type=advert type=bogus").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getNumRules(), 5);
  EXPECT_EQ(cli(filter, "add type=advert,type=").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getNumRules(), 5);
}

// sender=/text=/chan= can only ever be decided on decrypted group traffic: a
// rule narrowed to envelope-only types would sit deferred forever, so the add
// is refused wholesale instead of accepting a rule that can never fire.
TEST_F(FilterTest, ContentGuardRejectsTypesThatNeverDecrypt) {
  EXPECT_EQ(cli(filter, "add type=advert sender=^Bot$"),
            "Err - value");
  EXPECT_EQ(cli(filter, "add type=req,anonreq text=hi"),
            "Err - value");
  // chan= auto-provisions before the guard fires: the rollback removes it again
  EXPECT_EQ(cli(filter, "add type=msg chan=#x"),
            "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);
  EXPECT_EQ(filter.findChannel("#x"), nullptr);
  // a group type — or no type= at all, or the wildcard — keeps working
  expectOk(filter, "add type=txt sender=^Bot$");
  expectOk(filter, "add type=advert,txt chan=#x");
  expectOk(filter, "add sender=^Bot$");
  expectOk(filter, "add type=any sender=^Bot$");
}

TEST_F(FilterTest, SrcGuardRejectsImpossibleCombinations) {
  // src= only matches req/response/msg/path, so combined guards cannot fire
  EXPECT_EQ(cli(filter, "add src=A7 sender=^Bot$"), "Err - value");
  EXPECT_EQ(cli(filter, "add src=A7 chan=#test"), "Err - value");
  EXPECT_EQ(cli(filter, "add src=A7 chanhash=AA"), "Err - value");
  EXPECT_EQ(cli(filter, "add src=A7 type=txt"), "Err - value");
  EXPECT_EQ(cli(filter, "add src=A7 type=anonreq,advert"), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);
  EXPECT_EQ(filter.findChannel("#test"), nullptr);
  // a src-capable type beside others still matches only the src-capable ones
  expectOk(filter, "add src=A7 type=msg,advert");
  expectOk(filter, "add type=any src=A7");
  expectOk(filter, "add src=A7 type=req,response");
}

TEST_F(FilterTest, RepeatedChanPredicateReplaces) {
  ASSERT_EQ(cli(filter, "chan add #a 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  ASSERT_EQ(cli(filter, "chan add #b 00112233445566778899aabbccddee00").substr(0, 3), "OK ");

  // the second chan= wins: only #b is in the mask
  ASSERT_EQ(cli(filter, "add chan=#a chan=#b"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->chan_mask, 1 << filter.indexOfChannel("#b"));

  // either order, and chanhash= is a separate predicate that survives
  ASSERT_EQ(cli(filter, "add chanhash=E6 chan=#a"), "OK - rule 1 added");
  EXPECT_EQ(filter.getRule(1)->chan_mask, 1 << filter.indexOfChannel("#a"));
  EXPECT_NE(filter.getRule(1)->chan_flags & FILTER_CHANFLG_HASH_SET, 0);
  ASSERT_EQ(cli(filter, "add chan=#a chanhash=E6"), "OK - rule 2 added");
  EXPECT_EQ(filter.getRule(2)->chan_mask, 1 << filter.indexOfChannel("#a"));
  EXPECT_NE(filter.getRule(2)->chan_flags & FILTER_CHANFLG_HASH_SET, 0);
}

TEST_F(FilterTest, RepeatedPathPredicateReplacesWholesale) {
  // replacing a long chain with a short one must leave no stale path bytes
  // behind, so it must be indistinguishable from adding the short chain
  // directly — down to the saved rule record, which carries the path bytes
  ASSERT_EQ(cli(filter, "add path=^11223344>55667788$ path=^11$"), "OK - rule 0 added");
  ASSERT_EQ(cli(filter, "add path=^11$"), "OK - rule 1 added");

  filter.save(&fs);
  const std::vector<uint8_t>& cfg = fs.files[CFG_FILE];
  ASSERT_GE(cfg.size(), (size_t)(7 + 2 * FILTER_RULE_V7_BYTES));
  EXPECT_EQ(memcmp(&cfg[7], &cfg[7 + FILTER_RULE_V7_BYTES], FILTER_RULE_V7_BYTES), 0);
}

TEST_F(FilterTest, FailedLaterValueRollsBackAutoProvisionedChan) {
  EXPECT_EQ(cli(filter, "add chan=#keep chan=#drop type=bogus").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getNumRules(), 0);
  // both auto-provisioned names go: a failed add leaves no key behind
  EXPECT_EQ(filter.findChannel("#keep"), nullptr);
  EXPECT_EQ(filter.findChannel("#drop"), nullptr);
  EXPECT_EQ(filter.getNumChannels(), 1);   // only Public

  // ... but a successful add may leave an earlier auto-provisioned name in place
  ASSERT_EQ(cli(filter, "add chan=#keep chan=#drop").substr(0, 3), "OK ");
  EXPECT_EQ(filter.getNumChannels(), 3);
}

TEST_F(FilterTest, AddRoutePredicate) {
  expectOk(filter, "add route=flood");
  EXPECT_EQ(filter.getRule(0)->route_mask, FILTER_ROUTE_FLOOD);
  expectOk(filter, "add route=direct");
  EXPECT_EQ(filter.getRule(1)->route_mask, FILTER_ROUTE_DIRECT);
}

TEST_F(FilterTest, AddIntervalPredicates) {
  expectOk(filter, "add hops=[2,*] len=(10,100] snr=[-3.25,0.5]");
  FilterRule* r = filter.getRule(0);
  // '[' + ']' set both INC bits; HI_INC is redundant beside HI_ANY but harmless
  EXPECT_EQ(r->hops.flags, FILTER_IV_LO_INC | FILTER_IV_HI_INC | FILTER_IV_HI_ANY);
  EXPECT_EQ(r->hops.lo, 2);
  EXPECT_EQ(r->len.flags, FILTER_IV_HI_INC);   // lo exclusive, hi inclusive
  EXPECT_EQ(r->len.lo, 10);
  EXPECT_EQ(r->len.hi, 100);
  // snr in quarter-dB: -3.25 dB -> -13, 0.5 dB -> 2
  EXPECT_EQ(r->snr.flags, FILTER_IV_LO_INC | FILTER_IV_HI_INC);
  EXPECT_EQ(r->snr.lo, (uint16_t)(int16_t)-13);
  EXPECT_EQ(r->snr.hi, 2);
}

TEST_F(FilterTest, AddBareValueIsExactInterval) {
  expectOk(filter, "add hops=3");
  FilterRule* r = filter.getRule(0);
  EXPECT_EQ(r->hops.flags, FILTER_IV_LO_INC | FILTER_IV_HI_INC);
  EXPECT_EQ(r->hops.lo, 3);
  EXPECT_EQ(r->hops.hi, 3);
}

TEST_F(FilterTest, AddAsteriskAsteriskLeavesPredicateUnset) {
  expectOk(filter, "add hops=(*,*)");
  EXPECT_EQ(filter.getRule(0)->hops.flags, 0);   // wildcard = no predicate
}

TEST_F(FilterTest, AddPathPredicate) {
  expectOk(filter, "add path=^A1B2>CC$");
  FilterRule* r = filter.getRule(0);
  EXPECT_EQ(r->path.count, 2);
  EXPECT_EQ(r->path.pos, FILTER_PATH_FIRST | FILTER_PATH_LAST);   // both anchors
  EXPECT_EQ(r->path.len[0], 2);
  EXPECT_EQ(r->path.bytes[0][0], 0xA1);
  EXPECT_EQ(r->path.bytes[0][1], 0xB2);
  EXPECT_EQ(r->path.len[1], 1);
  EXPECT_EQ(r->path.bytes[1][0], 0xCC);

  // single anchors stay as before
  expectOk(filter, "add path=BB$");
  EXPECT_EQ(filter.getRule(1)->path.pos, FILTER_PATH_LAST);
  expectOk(filter, "add path=^CC");
  EXPECT_EQ(filter.getRule(2)->path.pos, FILTER_PATH_FIRST);
}

TEST_F(FilterTest, AddHsizePredicate) {
  expectOk(filter, "add hsize=1,2,4");
  EXPECT_EQ(filter.getRule(0)->hash_size_mask, 0x0B);
}

TEST_F(FilterTest, AddChanAutoProvisionsHashChannels) {
  expectOk(filter, "add chan=#fresh,#other");
  // both names auto-added to the store with derived PSKs
  FilterChannel* a = filter.findChannel("#fresh");
  FilterChannel* b = filter.findChannel("#other");
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(a->secret_len, 16);
  // secret is sha256(name)[0..15] per the companion protocol
  uint8_t digest[32];
  mesh::Utils::sha256(digest, sizeof(digest), (const uint8_t*)"#fresh", 6);
  EXPECT_EQ(memcmp(a->secret, digest, 16), 0);
  EXPECT_EQ(filter.getRule(0)->chan_flags, FILTER_CHANFLG_MASK_SET);
}

TEST_F(FilterTest, AddRollsBackAutoProvisionedChannels) {
  // a rejected later param must not leave a '#' key in the store: it would
  // keep the repeater decrypting that channel
  EXPECT_EQ(cli(filter, "add chan=#leaky type=wat"), "Err - not found");
  EXPECT_EQ(filter.getNumRules(), 0);
  EXPECT_EQ(filter.getNumChannels(), 1);            // only Public is left
  EXPECT_EQ(filter.findChannel("#leaky"), nullptr);
  // ...and a later successful add still provisions
  expectOk(filter, "add chan=#fresh");
  EXPECT_NE(filter.findChannel("#fresh"), nullptr);
  EXPECT_EQ(filter.getNumChannels(), 2);
}

TEST_F(FilterTest, AddRegionPredicateCanonicalizesViaPrefix) {
  expectOk(filter, "add region=TestN");
  EXPECT_STREQ(filter.getRule(0)->regions, "TestNorth");   // prefix lookup
  expectOk(filter, "add region=*,TestS");
  EXPECT_STREQ(filter.getRule(1)->regions, "unscoped,TestSouth");
}

TEST_F(FilterTest, AddSenderAndTextPatterns) {
  expectOk(filter, "add sender=^SpamBot$ text=^BEACON");
  EXPECT_STREQ(filter.getRule(0)->sender, "^SpamBot$");
  EXPECT_STREQ(filter.getRule(0)->text, "^BEACON");
}

TEST_F(FilterTest, AddQuotedTextWithSpaces) {
  expectOk(filter, "add text=\"^RX in place\"");
  EXPECT_STREQ(filter.getRule(0)->text, "^RX in place");
  auto payload = makeGroupText("Alice", "RX in place now");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, SenderAndTextPredicatesCombine) {
  expectOk(filter, "add sender=^SpamBot text=\"^RX in place\"");
  auto chan = channelFromStore(filter, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  auto hit = makeGroupText("SpamBot", "RX in place");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, hit.data,
                                hit.len, nullptr),
            FILTER_ACT_DROP);
  auto wrongSender = makeGroupText("OtherGuy", "RX in place");
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, wrongSender.data,
                                wrongSender.len, nullptr),
            FILTER_ACT_ALLOW);
}

TEST_F(FilterTest, GetQuotesValuesContainingSpaces) {
  expectOk(filter, "add sender=^SpamBot text=\"^RX in place\"");
  EXPECT_NE(cli(filter, "get 0").find("sender=^SpamBot text=\"^RX in place\""),
            std::string::npos);
}

TEST_F(FilterTest, AddForwardAction) {
  expectOk(filter, "add sender=x action=forward");
  EXPECT_EQ(filter.getRule(0)->action, FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->action, 2);   // byte value is the old logonly: configs load identically
}

// ---------------------------------------------------------------- filter add: rejection + rollback

TEST_F(FilterTest, AddRejectsBadValues) {
  struct { const char* cmd; const char* err_fragment; } cases[] = {
    { "add foo=bar", "Err - not found" },
    { "add nokeyvalue", "Err - value" },
    { "add type=wat", "Err - not found" },
    { "add route=sideways", "Err - value" },
    { "add hops=[2", "Err - value" },
    { "add hops=[a,b]", "Err - value" },
    { "add hops=70000", "Err - value" },   // int16 endpoint guard
    { "add len=[2,*", "Err - value" },
    { "add snr=abc", "Err - value" },
    { "add rssi=abc", "Err - value" },
    { "add rssi=50000", "Err - value" },   // int16 endpoint guard
    { "add src=zz", "Err - value" },
    { "add src=A", "Err - value" },
    { "add src=A7,", "Err - value" },
    { "add src=", "Err - value" },
    { "add src=01,02,03,04,05", "Err - range" },
    { "add path=zz", "Err - value" },          // not hex
    { "add path=A", "Err - value" },           // odd nibble
    { "add hsize=5", "Err - range" },
    { "add hsize=2x", "Err - range" },   // atoi() would have read 2
    { "add chanhash=ABCD", "Err - value" },
    { "add chanhash=11223344", "Err - value" },   // fits a path entry, not chanhash
    { "add chan=nosuchchan", "Err - not found" },   // non-# names must exist
    { "add region=Nowhere", "Err - not found" },
    { "add action=ban", "Err - value" },
    { "add action=logonly", "Err - value" },   // renamed keyword
    { "add sender=[a", "Err - value" },  // compile check rejects
    { "add text=[a", "Err - value" },      // compile check rejects
    { "add text=", "Err - value" },                // empty regex matches everything
    { "add sender=", "Err - value" },
    { "add chan=#", "Err - name" },           // bare '#' = empty hashtag
    { "add text=\"unterminated", "Err - usage" },
  };
  for (auto& c : cases) {
    EXPECT_EQ(cli(filter, c.cmd).find(c.err_fragment), 0) << c.cmd;
    EXPECT_EQ(filter.getNumRules(), 0) << c.cmd;   // rolled back, no half-rule
  }
}

// ---------------------------------------------------------------- throttle=

TEST_F(FilterTest, ThrottleCliRoundTrip) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=advert throttle=60");
  std::string g0 = cli(filter, "get 0");
  std::string g1 = cli(filter, "get 1");
  EXPECT_EQ(g0.find(" throttle="), std::string::npos);   // unset: no tokens at all
  EXPECT_EQ(g0.find(" pass="), std::string::npos);
  EXPECT_NE(g1.find(" throttle=60"), std::string::npos);   // echo round-trips
  EXPECT_NE(g1.find(" pass=0"), std::string::npos);        // pass= now rides the stats tail
  filter.getRule(1)->throttle_pass = 3;
  std::string g1b = cli(filter, "get 1");
  EXPECT_NE(g1b.find(" throttle=60"), std::string::npos);
  EXPECT_NE(g1b.find(" pass=3"), std::string::npos);

  // throttle lands in the persisted record, so the two rules' saved bytes differ
  filter.save(&fs);
  const std::vector<uint8_t>& cfg = fs.files[CFG_FILE];
  ASSERT_GE(cfg.size(), (size_t)(7 + 2 * FILTER_RULE_V7_BYTES));
  EXPECT_NE(memcmp(&cfg[7], &cfg[7 + FILTER_RULE_V7_BYTES], FILTER_RULE_V7_BYTES), 0);
}

TEST_F(FilterTest, ThrottleCliRejects) {
  EXPECT_EQ(cli(filter, "add throttle=0"), "Err - range");
  EXPECT_EQ(cli(filter, "add throttle=65536"), "Err - range");
  EXPECT_EQ(cli(filter, "add throttle=abc"), "Err - range");
  EXPECT_EQ(cli(filter, "add throttle=60s"), "Err - range");
  EXPECT_EQ(cli(filter, "add throttle=-1"), "Err - range");
  EXPECT_EQ(cli(filter, "add throttle="), "Err - range");
  EXPECT_EQ(filter.getNumRules(), 0);   // every reject rolls the half-added rule back
}

TEST_F(FilterTest, ThrottleGetFullyLoadedRuleTruncatesAtReplyBuffer) {
  // every predicate set, throttle= at max width: the rule body alone fills the
  // reply bound, so the last predicate is abbreviated ("..") and the stats
  // tail after it is cut
  ASSERT_EQ(cli(filter, "add type=txt route=flood hops=1 len=1 snr=0 path=^10$ "
                        "hsize=1 chan=#t chanhash=AA region=TestNorth sender=\"^X\" "
                        "text=\"^y\" prob=50 throttle=65535"),
            "OK - rule 0 added");
  std::string reply = cli(filter, "get 0");
  EXPECT_EQ(reply.size(), (size_t)CLI_REPLY_MAX - 1);   // pinned truncation
  EXPECT_NE(reply.find("prob=50"), std::string::npos);  // the last field that fits whole
  EXPECT_EQ(reply.find("air="), std::string::npos);     // the stats tail truncates
}

TEST_F(FilterTest, AddRejectsOverlongRegexWithoutTruncating) {
  std::string cmd = "add sender=";
  cmd += std::string(40, 'a');
  EXPECT_EQ(cli(filter, cmd.c_str()), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, AddAcceptsAlternationAndGetRoundTrips) {
  ASSERT_EQ(cli(filter, "add sender=^Alice$|^Bob$ text=^PING$|^PONG$"),
            "OK - rule 0 added");
  // get output must stay valid add input: the pattern round-trips verbatim
  std::string got = cli(filter, "get 0");
  EXPECT_NE(got.find("sender=^Alice$|^Bob$"), std::string::npos);
  EXPECT_NE(got.find("text=^PING$|^PONG$"), std::string::npos);
  EXPECT_EQ(strcmp(filter.getRule(0)->sender, "^Alice$|^Bob$"), 0);
  EXPECT_EQ(strcmp(filter.getRule(0)->text, "^PING$|^PONG$"), 0);
}

TEST_F(FilterTest, AddAcceptsGroupedSpellingButItDoesNotMatchAlice) {
  // no groups: the '|' splits, so sender=^(Alice|Bob)$ is the alternatives
  // "^(Alice" and "Bob)$" — the rule matches neither Alice nor Bob
  ASSERT_EQ(cli(filter, "add sender=^(Alice|Bob)$"), "OK - rule 0 added");
  auto chan = channelFromStore(filter, 0);
  auto from_alice = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, from_alice.len);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, from_alice.data,
                                from_alice.len, nullptr),
            FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
}

TEST_F(FilterTest, AddRejectsAlternationStructure) {
  EXPECT_EQ(cli(filter, "add sender=A|"), "Err - value");
  EXPECT_EQ(cli(filter, "add text=|A"), "Err - value");
  EXPECT_EQ(cli(filter, "add sender=A||B"), "Err - value");
  EXPECT_EQ(cli(filter, "add text=a|b|c|d|e|f|g|h|i"),
            "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);   // every reject rolls the half-added rule back
  // a broken branch keeps the pre-existing engine wording
  EXPECT_EQ(cli(filter, "add sender=A|[a"), "Err - value");
  EXPECT_EQ(cli(filter, "add sender=Alice\\|Bob"), "OK - rule 0 added");   // escaped pipe
  EXPECT_NE(cli(filter, "get 0").find("sender=Alice\\|Bob"), std::string::npos);
}

TEST_F(FilterTest, AddPathRejectsEmptySegments) {
  // parseHexHash needs >= 2 hex chars, so empty chain segments must fail
  EXPECT_EQ(cli(filter, "add path=10>"), "Err - value");
  EXPECT_EQ(cli(filter, "add path=>10"), "Err - value");
  EXPECT_EQ(cli(filter, "add path=10>>20"), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, LongCommandIsTruncatedSafely) {
  // the remote-CLI layer caps commands at 160 B; filterCLI() itself must also
  // be safe with longer input (bounded copy -> clean regex-length rejection)
  std::string cmd = "add text=" + std::string(300, 'a');
  std::string reply = cli(filter, cmd.c_str());
  EXPECT_EQ(reply.substr(0, 5), "Err -");
  EXPECT_LE(reply.size(), (size_t)MAX_PACKET_PAYLOAD);
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, AddRejectsWhenFull) {
  for (int i = 0; i < FILTER_MAX_RULES; i++) filter.addRule();
  EXPECT_EQ(cli(filter, "add type=advert"), "Err - full");
}

TEST_F(FilterTest, LongTokenErrorsStayWithinReplyBuffer) {
  // token echoes (unknown param / expected key=value) are user-supplied and
  // unbounded; replies must never exceed the real 160 B CLI reply buffer
  // (mesh path reply is &temp[5] of temp[166])
  std::string long_tok(150, 'a');
  std::string reply = cli(filter, ("add " + long_tok).c_str());
  EXPECT_LE(reply.size(), (size_t)CLI_REPLY_MAX - 1);
  EXPECT_EQ(reply.find("Err - value"), 0);

  reply = cli(filter, ("add " + long_tok + "=x").c_str());
  EXPECT_LE(reply.size(), (size_t)CLI_REPLY_MAX - 1);
  EXPECT_EQ(reply.find("Err - not found"), 0);
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, RuleIdxRejectsNonNumeric) {
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "get abc").substr(0, 5), "Err -");   // atoi() would silently pick rule 0
  EXPECT_EQ(cli(filter, "disable abc").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "enable 1x").substr(0, 5), "Err -");
  EXPECT_EQ(filter.getRule(0)->enabled, true);   // untouched by the rejects
}

TEST_F(FilterTest, RuleIdxRejectsNegativeHexAndHuge) {
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "get -1").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "del -1").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "get 0x10").substr(0, 5), "Err -");   // must not atoi() down to rule 0
  EXPECT_EQ(cli(filter, "get 99999").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "disable 99999999999999").substr(0, 5), "Err -");   // overflows int
  EXPECT_EQ(cli(filter, "get 0").find("drop type=advert"), 0);   // genuine rule 0 still reachable
}

TEST_F(FilterTest, ChanAddRejectsBareHash) {
  EXPECT_EQ(cli(filter, "chan add #"), "Err - name");
  EXPECT_EQ(cli(filter, "chan add"), "Err - usage");
}

// ---------------------------------------------------------------- rule bookkeeping

TEST_F(FilterTest, GetEnableDisableDelClear) {
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "get 0").find("drop type=advert"), 0);   // enabled is implicit

  EXPECT_EQ(cli(filter, "disable 0"), "OK - rule 0 disabled");
  EXPECT_FALSE(filter.getRule(0)->enabled);
  EXPECT_EQ(cli(filter, "get 0").find("disabled drop type=advert"), 0);
  EXPECT_EQ(cli(filter, "enable 0"), "OK - rule 0 enabled");
  EXPECT_TRUE(filter.getRule(0)->enabled);
  EXPECT_EQ(cli(filter, "get 0").find("drop type=advert"), 0);

  EXPECT_EQ(cli(filter, "get 5"), "Err - not found");
  EXPECT_EQ(cli(filter, "del 5"), "Err - not found");
  EXPECT_EQ(cli(filter, "del"), "Err - value");

  expectOk(filter, "add type=txt");
  EXPECT_EQ(cli(filter, "del 0"), "OK - rule 0 deleted");
  EXPECT_EQ(filter.getNumRules(), 1);

  EXPECT_EQ(cli(filter, "clear"), "OK - rules cleared (chans kept)");
  EXPECT_EQ(filter.getNumRules(), 0);
}

TEST_F(FilterTest, ListAndStatsOutput) {
  expectOk(filter, "add type=advert");
  filter.getRule(0)->hits = 3;
  EXPECT_EQ(cli(filter, "list"), "0: drop type=advert");   // no header, no stats

  std::string stats = cli(filter, "stats");
  EXPECT_EQ(stats.find("lim:0 abort:0 air:0s:0%; hits: 0:3"), 0);
}

TEST_F(FilterTest, ListEmpty) {
  EXPECT_EQ(cli(filter, "list"), "no rules");
}

TEST_F(FilterTest, ListRejectsBadStart) {
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "list 1"), "Err - range");
  EXPECT_EQ(cli(filter, "list 99").substr(0, 5), "Err -");   // past the rule capacity
  EXPECT_EQ(cli(filter, "list -1").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "list junk"), "Err - usage");
}

TEST_F(FilterTest, ListOmitsEnabledAndShowsDisabled) {
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "list"), "0: drop type=advert");           // enabled is silent
  expectOk(filter, "disable 0");
  EXPECT_EQ(cli(filter, "list"), "0: disabled drop type=advert");  // only the rarer state spends a word
}

TEST_F(FilterTest, ListEntryBodyMatchesGetBody) {
  expectOk(filter, "add chan=#test sender=^bob throttle=60");
  filter.getRule(0)->hits = 5;
  filter.getRule(0)->throttle_pass = 12;
  std::string list = cli(filter, "list");
  std::string get = cli(filter, "get 0");
  ASSERT_EQ(list.substr(0, 3), "0: ");
  // the list entry is exactly the get line's body, before the stats tail
  EXPECT_EQ(list.substr(3), get.substr(0, get.find(" hits=")));
  EXPECT_EQ(list.find("hits="), std::string::npos);   // list never shows counters
}

TEST_F(FilterTest, ListAbbreviatesOversizedRuleAtFieldBoundary) {
  // every predicate set, throttle= at max width: the body cannot fit a page
  ASSERT_EQ(cli(filter, "add type=txt route=flood hops=1 len=1 snr=0 path=^10$ "
                        "hsize=1 chan=#t chanhash=AA region=TestNorth sender=\"^X\" "
                        "text=\"^y\" prob=50 throttle=65535"),
            "OK - rule 0 added");
  std::string page = cli(filter, "list");
  EXPECT_NE(page.find("prob=50"), std::string::npos);          // the last field that fits, whole
  EXPECT_EQ(page.find("throttle=65535"), std::string::npos);   // cut at its boundary, not partially
  ASSERT_GE(page.size(), 2u);
  EXPECT_EQ(page.compare(page.size() - 2, 2, ".."), 0);        // the in-rule abbreviation marker

  // get renders the same abbreviated body, then the stats tail — which is what
  // the reply bound cuts
  std::string full = cli(filter, "get 0");
  EXPECT_EQ(full.size(), (size_t)CLI_REPLY_MAX - 1);
  EXPECT_NE(full.find("prob=50.."), std::string::npos);   // the same field boundary
  EXPECT_EQ(full.find("air="), std::string::npos);
}

TEST_F(FilterTest, ListPaginatesAndTerminates) {
  // rules long enough that five cannot fit one reply
  const std::string s(20, 'a'), t(20, 'b');
  for (int i = 0; i < 5; i++) expectOk(filter, ("add sender=" + s + " text=" + t).c_str());

  std::string page = cli(filter, "list");
  ASSERT_GT(page.size(), 0u);
  EXPECT_EQ(page.compare(page.size() - 3, 3, "..."), 0) << "five long rules must not fit one page";

  std::vector<int> seen;
  std::vector<std::string> pages{ page };
  while (true) {
    size_t marker = page.rfind("\n...");
    if (marker == std::string::npos) break;
    // resume at the first index not shown on this page
    size_t last_nl = page.rfind('\n', marker - 1);
    int resume = atoi(page.substr(last_nl + 1, marker - last_nl - 1).c_str()) + 1;
    page = cli(filter, ("list " + std::to_string(resume)).c_str());
    pages.push_back(page);
    ASSERT_LT(pages.size(), (size_t)20) << "pagination never terminates";
  }

  // together the pages name every rule exactly once, in order
  for (const std::string& p : pages) {
    std::string body = p;
    if (body.size() >= 3 && body.compare(body.size() - 3, 3, "...") == 0) body.resize(body.size() - 3);
    while (!body.empty() && body.back() == '\n') body.pop_back();
    for (size_t pos = 0; pos <= body.size();) {
      size_t nl = body.find('\n', pos);
      std::string line = body.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      size_t colon = line.find(": ");
      ASSERT_NE(colon, std::string::npos) << line;
      int idx = atoi(line.substr(0, colon).c_str());
      EXPECT_EQ(std::find(seen.begin(), seen.end(), idx), seen.end()) << "repeated index " << idx;
      seen.push_back(idx);
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
  }
  ASSERT_EQ(seen.size(), 5u);
  for (int i = 0; i < 5; i++) EXPECT_EQ(seen[i], i) << "coverage gap at " << i;

  // the final page carried no continuation marker
  EXPECT_EQ(pages.back().find("..."), std::string::npos);
}

// ---------------------------------------------------------------- channel store

TEST_F(FilterTest, ChanAddNamedRequiresPsk) {
  EXPECT_EQ(cli(filter, "chan add nodata"), "Err - psk");
  // 16-byte psk, named channel
  std::string reply = cli(filter, "chan add backup 00112233445566778899aabbccddeeff");
  EXPECT_EQ(reply.find("OK - chan backup h="), 0);
  FilterChannel* ch = filter.findChannel("backup");
  ASSERT_NE(ch, nullptr);
  EXPECT_EQ(ch->secret_len, 16);
}

TEST_F(FilterTest, ChanAddErrors) {
  EXPECT_EQ(cli(filter, "chan"), cli(filter, "chan list"));   // bare = list
  EXPECT_EQ(cli(filter, "chan add"), "Err - usage");
  EXPECT_EQ(cli(filter, "chan add Public"), "Err - exists");
  EXPECT_EQ(cli(filter, "chan add #x deadbeef"), "Err - psk");  // odd length
  std::string long_name(FILTER_CHAN_NAME_LEN, 'n');
  EXPECT_EQ(cli(filter, ("chan add " + long_name).c_str()), "Err - name");
  EXPECT_EQ(cli(filter, "chan del nosuch"), "Err - not found");
}

TEST_F(FilterTest, ChanAddRejectsBadPskLength) {
  // psk must be exactly 16 or 32 bytes of hex
  EXPECT_EQ(cli(filter, "chan add bad1 0011"), "Err - psk");
  EXPECT_EQ(cli(filter, "chan add bad2 001122334455667788990011223344556677"), "Err - psk");
  EXPECT_EQ(cli(filter, "chan add bad3 00112233445566778899001122334455667788"), "Err - psk");  // 33 bytes
  EXPECT_EQ(cli(filter, "chan add bad4 0011223344556677889900112233445566778899aabb"), "Err - psk");  // 19 bytes, odd
  EXPECT_EQ(cli(filter, "chan add bad5 zz112233445566778899001122334455"), "Err - value");  // 32 chars, not hex
  EXPECT_EQ(filter.getNumChannels(), 1);   // none of them stored anything
}

TEST_F(FilterTest, ChanAddKeepsStoreIntactAfterRejectedKey) {
  // a rejected key must not have written anywhere: the live store is unchanged
  // and the next unused slot is still pristine
  ASSERT_EQ(cli(filter, "chan add keep 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  FilterChannel before = *filter.getChannel(0);
  FilterChannel snapshot_keep = *filter.getChannel(1);

  EXPECT_EQ(cli(filter, "chan add bad 00112233445566778899aabbccddeeff0011"), "Err - psk");
  EXPECT_EQ(cli(filter, "chan add bad 00112233445566778899aabbccddeeff00"), "Err - psk");

  EXPECT_EQ(filter.getNumChannels(), 2);   // no new entry either way
  EXPECT_EQ(memcmp(&before, filter.getChannel(0), sizeof(before)), 0);
  EXPECT_EQ(filter.findChannel("bad"), nullptr);
  // the slot the failed adds would have used is still empty
  EXPECT_EQ(filter.getChannel(2)->name[0], 0);
  EXPECT_EQ(memcmp(&snapshot_keep, filter.getChannel(1), sizeof(snapshot_keep)), 0);
}

TEST_F(FilterTest, ChanNameRejectsUnrepresentableChars) {
  // a name has to survive a chan= list, so ',', '=', '"' and control chars are
  // refused; an ordinary space is fine (quoted)
  EXPECT_EQ(cli(filter, "chan add \"a,b\" 00112233445566778899aabbccddeeff"),
            "Err - name");
  EXPECT_EQ(cli(filter, "chan add \"a=b\" 00112233445566778899aabbccddeeff"),
            "Err - name");
  EXPECT_EQ(filter.getNumChannels(), 1);   // only Public

  EXPECT_EQ(cli(filter, "chan add \"two words\" 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  ASSERT_NE(filter.findChannel("two words"), nullptr);
}

TEST_F(FilterTest, ChanNameValidationIsSharedByEveryCreationPath) {
  // addChannel() is the single gate: the CLI, `filter add chan=#x`
  // auto-provisioning and the direct API all refuse the same names
  const char* KEY = "00112233445566778899aabbccddeeff";
  EXPECT_EQ(filter.addChannel("a,b", KEY), nullptr);
  EXPECT_EQ(filter.addChannel("a=b", KEY), nullptr);
  EXPECT_EQ(filter.addChannel("a\"b", KEY), nullptr);
  std::string ctl = "a";
  ctl += '\t';
  ctl += "b";
  EXPECT_EQ(filter.addChannel(ctl.c_str(), KEY), nullptr);
  EXPECT_EQ(filter.addChannel("ctrl\x01", KEY), nullptr);
  EXPECT_EQ(filter.getNumChannels(), 1);
  // hashtag names go through the same gate
  EXPECT_EQ(filter.addChannel("#a,b", NULL), nullptr);

  // a space is allowed through every path
  ASSERT_NE(filter.addChannel("a b", KEY), nullptr);
  EXPECT_EQ(cli(filter, "add chan=\"a b\""), "OK - rule 0 added");
}

TEST_F(FilterTest, QuotedChanNameSurvivesRuleRoundTrip) {
  ASSERT_EQ(cli(filter, "chan add \"two words\" 00112233445566778899aabbccddeeff").substr(0, 3), "OK ");
  ASSERT_EQ(cli(filter, "add chan=\"two words\""), "OK - rule 0 added");
  // the printed value is quoted, so nextToken keeps it one token
  std::string got = cli(filter, "get 0");
  EXPECT_NE(got.find("chan=\"two words\""), std::string::npos);
  // and feeding it back is accepted (predicate snippet only)
  EXPECT_EQ(cli(filter, "add chan=\"two words\""), "OK - rule 1 added");
}

// Hex-encode a key buffer (test-only helper for the collision fixtures).
static std::string hexKey(const uint8_t* k, size_t n) {
  std::string s;
  char t[3];
  for (size_t i = 0; i < n; i++) { snprintf(t, sizeof(t), "%02x", k[i]); s += t; }
  return s;
}

// A DIFFERENT 16-byte key whose on-air tag (sha256(secret)[0]) is `tag`. The
// tag is one byte wide, so such a key always exists and turns up within a few
// hundred tries — the collision group below is real, not simulated.
static std::string findKeyWithTag(uint8_t tag) {
  uint8_t key[16];
  for (uint32_t n = 0; n < 200000u; n++) {
    memset(key, 0, sizeof(key));
    key[0] = n & 0xff;
    key[1] = (n >> 8) & 0xff;
    uint8_t h[32];
    mesh::Utils::sha256(h, sizeof(h), key, sizeof(key));
    if (h[0] == tag) return hexKey(key, sizeof(key));
  }
  return "";
}

TEST_F(FilterTest, ChanAddNotesSharedHashKeys) {
  // core tries at most four distinct keys per on-air tag (Mesh.cpp); an alias of
  // an existing key is free, a second DISTINCT key is worth saying out loud
  const char* KEY = "00112233445566778899aabbccddeeff";
  std::string first = cli(filter, (std::string("chan add one ") + KEY).c_str());
  EXPECT_NE(first.find("OK - chan one h="), std::string::npos);
  EXPECT_EQ(first.find("multiple keys"), std::string::npos);

  // same key under another name = alias: still one key on the tag
  std::string alias = cli(filter, (std::string("chan add two ") + KEY).c_str());
  EXPECT_NE(alias.find("OK - chan two h="), std::string::npos);
  EXPECT_EQ(alias.find("multiple keys"), std::string::npos);

  // a different key that collides on the same one-byte tag
  std::string other = findKeyWithTag(filter.findChannel("one")->hash);
  ASSERT_FALSE(other.empty());
  std::string collide = cli(filter, ("chan add three " + other).c_str());
  EXPECT_NE(collide.find("OK - chan three h="), std::string::npos);
  EXPECT_NE(collide.find("multiple keys on this hash; core tries 4"), std::string::npos);
}

TEST_F(FilterTest, SearchChannelsSkipsAliasKeys) {
  const char* KEY = "00112233445566778899aabbccddeeff";
  ASSERT_EQ(cli(filter, (std::string("chan add base ") + KEY).c_str()).substr(0, 3), "OK ");
  uint8_t tag = filter.findChannel("base")->hash;
  uint8_t h[1] = { tag };

  // four aliases of one key: core sees a single candidate, not four
  for (int i = 0; i < 4; i++) {
    ASSERT_EQ(cli(filter, ("chan add alias" + std::to_string(i) + " " + KEY).c_str()).substr(0, 3), "OK ");
  }
  mesh::GroupChannel dest[4];
  EXPECT_EQ(filter.searchChannelsByHash(h, dest, 4), 1);

  // add a genuinely different channel sharing the tag: without deduplication it
  // would consume a fifth slot that core never has, so it would never decrypt
  std::string other = findKeyWithTag(tag);
  ASSERT_FALSE(other.empty());
  ASSERT_EQ(cli(filter, ("chan add other " + other).c_str()).substr(0, 3), "OK ");

  int n = filter.searchChannelsByHash(h, dest, 4);
  ASSERT_EQ(n, 2);   // the alias group plus the distinct key both still fit
  bool found_other = false;
  uint8_t other_secret[PUB_KEY_SIZE] = {0};
  for (int i = 0; i < 16; i++) {
    other_secret[i] = (uint8_t)strtoul(other.substr(i * 2, 2).c_str(), NULL, 16);
  }
  for (int i = 0; i < n; i++) if (memcmp(dest[i].secret, other_secret, PUB_KEY_SIZE) == 0) found_other = true;
  EXPECT_TRUE(found_other);
}

TEST_F(FilterTest, SearchChannelsRespectsCapacityAndFilterOff) {
  const char* KEY = "00112233445566778899aabbccddeeff";
  for (int i = 0; i < 3; i++) {
    ASSERT_EQ(cli(filter, ("chan add c" + std::to_string(i) + " " + KEY).c_str()).substr(0, 3), "OK ");
  }
  uint8_t h[1] = { filter.findChannel("c0")->hash };
  mesh::GroupChannel dest[4];
  EXPECT_EQ(filter.searchChannelsByHash(h, dest, 0), 0);        // no capacity
  EXPECT_EQ(filter.searchChannelsByHash(h, dest, 1), 1);        // one slot: the alias group fits
  filter.setEnabled(false);
  EXPECT_EQ(filter.searchChannelsByHash(h, dest, 4), 0);        // rules off, spam off: stock behaviour
}

TEST_F(FilterTest, SearchChannelsWithSpamOnWhileRulesOff) {
  const char* KEY = "00112233445566778899aabbccddeeff";
  ASSERT_EQ(cli(filter, ("chan add c0 " + std::string(KEY)).c_str()).substr(0, 3), "OK ");
  uint8_t h[1] = { filter.findChannel("c0")->hash };
  mesh::GroupChannel dest[4];
  filter.setEnabled(false);
  EXPECT_EQ(filter.searchChannelsByHash(h, dest, 4), 0);        // spam off: stock behaviour
  ASSERT_EQ(cli(filter, "spam shadow"), "OK - spam shadow");
  EXPECT_GT(filter.searchChannelsByHash(h, dest, 4), 0);        // spam still needs keys to decrypt
}

TEST_F(FilterTest, ChanStoreFull) {
  // Public + 15 more fills the 16-slot store
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    ASSERT_EQ(cli(filter, ("chan add #full" + std::to_string(i)).c_str()).substr(0, 3), "OK ");
  }
  EXPECT_EQ(cli(filter, "chan add #onemore"), "Err - value");
}

TEST_F(FilterTest, AddChanAutoProvisionStoreFull) {
  // Public + 15 more fills the 16-slot store; auto-provision must report the
  // real reason, not "unknown chan"
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    ASSERT_EQ(cli(filter, ("chan add #full" + std::to_string(i)).c_str()).substr(0, 3), "OK ");
  }
  EXPECT_EQ(cli(filter, "add chan=#overflow"), "Err - full");
}

TEST_F(FilterTest, ChanDelRemapsRuleMasks) {
  expectOk(filter, "chan add #a");
  expectOk(filter, "chan add #b");
  expectOk(filter, "chan add #c");
  // store: 0=Public, 1=#a, 2=#b, 3=#c
  ASSERT_EQ(cli(filter, "add chan=#a,#b,#c"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->chan_mask, 0x0E);

  // deleting #a (idx 1) shifts #b/#c down one slot and drops the bit
  ASSERT_EQ(cli(filter, "chan del #a"), "OK - chan #a deleted");
  EXPECT_EQ(filter.getNumChannels(), 3);
  FilterRule* r = filter.getRule(0);
  EXPECT_EQ(r->chan_mask, 0x06);   // now #b (idx1), #c (idx2)

  // behaviourally: the rule still matches the delivered #b channel
  int b_idx = -1;
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, "#b") == 0) b_idx = i;
  }
  ASSERT_GE(b_idx, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, b_idx),
                                nullptr, 0, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, ChanDelRemapsMasksAtTheWidenedStoreEdge) {
  // chan_mask is 32 bits wide and the store can hold 32 channels: deleting the
  // LAST channel of a full store shifts by idx+1 == 32, which must yield no
  // "bits above" contribution at all (a naive chan_mask >> 32 is undefined)
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    ASSERT_EQ(cli(filter, ("chan add #c" + std::to_string(i)).c_str()).substr(0, 3), "OK ");
  }
  ASSERT_EQ(filter.getNumChannels(), FILTER_MAX_CHANNELS);
  int last = filter.indexOfChannel("#c30");
  int first = filter.indexOfChannel("Public");
  ASSERT_EQ(last, FILTER_MAX_CHANNELS - 1);
  ASSERT_EQ(first, 0);
  ASSERT_EQ(cli(filter, "add chan=Public,#c30"), "OK - rule 0 added");
  EXPECT_EQ(filter.getRule(0)->chan_mask, (1u << first) | (1u << last));

  ASSERT_EQ(cli(filter, "chan del #c30"), "OK - chan #c30 deleted");
  EXPECT_EQ(filter.getRule(0)->chan_mask, 1u << first);   // exactly Public, nothing above

  // behaviourally: the rule still matches the surviving named channel
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 10);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, first),
                                nullptr, 0, nullptr),
            FILTER_ACT_DROP);
}

TEST_F(FilterTest, ChanListStaysWithinReplyBuffer) {
  // real CLI reply buffers are 160 B (serial/ethernet reply[160]; mesh path is
  // &temp[5] of temp[166] — CliUtil.h caps the reply writer at CLI_REPLY_MAX for this);
  // a full chan list must never exceed that
  for (int i = 0; i < FILTER_MAX_CHANNELS - 1; i++) {
    ASSERT_EQ(cli(filter, ("chan add #c" + std::to_string(i)).c_str()).substr(0, 3), "OK ");
  }
  std::string reply = cli(filter, "chan list");
  EXPECT_LE(reply.size(), (size_t)CLI_REPLY_MAX - 1);   // radd leaves room for the NUL
  EXPECT_NE(reply.find("0:Public"), std::string::npos);   // clean, not garbage
}

TEST_F(FilterTest, ChanListCompactFormat) {
  std::string reply = cli(filter, "chan list");
  // "<idx>:<name>:<hash>" — Public's hash is sha256(its psk)[0]
  char expect_head[40];
  auto pub = filter.getChannel(0);
  snprintf(expect_head, sizeof(expect_head), "0:Public:%02X", pub->hash);
  EXPECT_NE(reply.find(expect_head), std::string::npos);
  EXPECT_EQ(reply.find("k"), std::string::npos);   // no keylen field in the compact format

  // a '#' channel with a companion-derived psk still lists like any other
  ASSERT_EQ(cli(filter, "chan add #derived").substr(0, 3), "OK ");
  reply = cli(filter, "chan list");
  EXPECT_NE(reply.find("#derived:"), std::string::npos);
}

// ---------------------------------------------------------------- ratelimit commands

TEST_F(FilterTest, RatelimitCommands) {
  EXPECT_EQ(cli(filter, "ratelimit"), "ratelimit advert 0h; cache 0");
  EXPECT_EQ(cli(filter, "ratelimit advert 48"), "OK - advert ratelimit 48h");
  EXPECT_EQ(filter.getAdvertRatelimit(), 48);
  EXPECT_EQ(cli(filter, "ratelimit advert 721"), "Err - range");
  EXPECT_EQ(cli(filter, "ratelimit advert -1"), "Err - range");
  EXPECT_EQ(cli(filter, "ratelimit advert 0"), "OK - advert ratelimit 0h");
  EXPECT_EQ(filter.getAdvertRatelimit(), 0);
  EXPECT_EQ(cli(filter, "ratelimit bogus"), "Err - usage");
  // a non-number must not be read as 0, which would silently turn the limiter off
  EXPECT_EQ(cli(filter, "ratelimit advert abc"), "Err - range");
  EXPECT_EQ(cli(filter, "ratelimit advert 12x"), "Err - range");
  EXPECT_EQ(cli(filter, "ratelimit advert"), "Err - range");
  EXPECT_EQ(filter.getAdvertRatelimit(), 0);
}

// ---------------------------------------------------------------- resetStats

TEST_F(FilterTest, ResetStatsClearsCounters) {
  expectOk(filter, "add type=advert");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  filter.checkPacket(&pkt, 0, nullptr);
  ASSERT_GT(filter.getRule(0)->hits, 0u);

  filter.resetStats();
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getLimiterDrops(), 0u);
}

// ============================================================
// UNIT TESTS: forward verdict + single-pass evaluation + filter move
// ============================================================

// Native tests for the terminal `forward` action (allowlist-within-a-
// denylist), the single-pass whole-rule evaluation it relies on, the
// checkContent() -> checkPacket() verdict stash, and `filter move`.

#include <gtest/gtest.h>

#include "FilterTestHelpers.h"

// index of a named channel in the store (-1 if absent)
static int storeIdx(FilterRules& filter, const char* name) {
  for (int i = 0; i < filter.getNumChannels(); i++) {
    if (strcmp(filter.getChannel(i)->name, name) == 0) return i;
  }
  return -1;
}

// run checkContent() on a decrypted "<sender>: <text>" group-text packet
// delivered on channel `chan_name` (packet written into `pkt` so its address
// stays stable for the verdict-stash tests)
static uint8_t contentCheck(FilterRules& filter, mesh::Packet& pkt, const char* chan_name,
                            const char* sender, const char* text) {
  auto payload = makeGroupText(sender, text);
  pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  int ci = storeIdx(filter, chan_name);
  EXPECT_GE(ci, 0) << chan_name;
  auto chan = channelFromStore(filter, ci);
  return filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data, payload.len, nullptr);
}

// ---------------------------------------------------------------- single-pass semantics

TEST_F(FilterTest, ForwardTerminalBeforeDrop) {
  // the allowlist idiom: Alice on #foo passes, everyone else is dropped
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add chan=#foo");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);   // terminal: later rules not consulted

  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Bob", "hi"), FILTER_ACT_DROP);   // rule 0 fails
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, DropBeforeForwardDropsEvenAlice) {
  // reversed order: the drop matches first and the forward is never reached
  expectOk(filter, "add chan=#foo");
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, ForwardShieldsPacketLevelRules) {
  // a forward verdict is terminal — the old two-pass model would have let the
  // packet-time chanhash scan drop the very packet rule 0 forwarded
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add type=txt");   // packet-level drop that also matches
  mesh::Packet pkt;
  ASSERT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  // (payload left byte-identical, as in the real relay flow: the stash is
  // keyed by pointer + content hash, so mutated bytes would forfeit it)
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_FORWARD);   // stash consumed
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, PacketRuleBeforeContentRulePreempts) {
  // a packet-level rule listed first is terminal at content time for a
  // decrypted group packet — the content rule behind it is not evaluated
  expectOk(filter, "add type=txt");                        // packet-level drop
  expectOk(filter, "add sender=^Alice action=forward");    // never reached
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, FirstMatchWinsMixedList) {
  // interleaved packet-level and content rules: exactly one hit per packet
  // across both scan entry points
  expectOk(filter, "add type=advert");                  // packet-level, no match
  expectOk(filter, "add sender=^Alice action=forward"); // content
  expectOk(filter, "add type=txt");                     // packet-level drop, shadowed
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
  EXPECT_EQ(filter.getRule(2)->hits, 0u);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_FORWARD);   // no rescan
}

TEST_F(FilterTest, ProbeBeforeDropCountsWhatDropWouldCatch) {
  // shadow-mode idiom: a forward probe immediately before the drop counts
  // exactly what the drop would catch, while the packet still passes
  expectOk(filter, "add chan=#foo action=forward");   // probe
  expectOk(filter, "add chan=#foo");                  // the drop it shadows
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Bob", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);

  // flip the probe to an enforcing rule: same traffic now drops
  ASSERT_EQ(cli(filter, "del 0"), "OK - rule 0 deleted");
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Bob", "hi"), FILTER_ACT_DROP);
}

TEST_F(FilterTest, TrailingCatchAllProbeCountsOnlyUnmatched) {
  // a catch-all forward rule at the END of the list only sees packets no
  // earlier rule matched, so it tallies surviving traffic
  expectOk(filter, "add chan=#memes");                 // drop
  expectOk(filter, "add type=txt action=forward");     // catch-all probe, last
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#memes", "Bob", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);   // drop short-circuits the probe

  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);   // untouched
  EXPECT_EQ(filter.getRule(1)->hits, 1u);   // probe tallies the survivor
}

TEST_F(FilterTest, DisabledForwardRuleSkipped) {
  // disabling the forward exception restores the channel drop for everyone
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add chan=#foo");
  ASSERT_EQ(cli(filter, "disable 0"), "OK - rule 0 disabled");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_DROP);
}

TEST_F(FilterTest, DisabledFilterForwardMoot) {
  // filter off: everything is allowed and no verdict is stashed — once the
  // filter is back on, the same packet is scanned normally
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add type=txt");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_ALLOW);
  ASSERT_EQ(cli(filter, "on"), "OK - filter on");
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);   // rule 1 scanned
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

// ---------------------------------------------------------------- packet classes

TEST_F(FilterTest, PacketOnlyForwardOnAdvertAndDirect) {
  // packet-level forward rules decide on traffic checkContent never sees
  expectOk(filter, "add type=advert route=flood action=forward");
  expectOk(filter, "add route=direct action=forward");
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);
  EXPECT_EQ(filter.checkPacket(&adv, 1000, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  auto direct = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_TXT_MSG, 10);
  EXPECT_EQ(filter.checkPacket(&direct, 1000, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, UndecryptedGroupPacketSkipsContentRules) {
  // group traffic that never decrypts only ever sees the packet-level scan
  expectOk(filter, "add chan=#neverseen");            // content rule (deferred)
  expectOk(filter, "add type=txt action=forward");    // packet-level
  expectOk(filter, "add type=advert");                // packet-level drop
  auto txt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);   // no checkContent ran
  EXPECT_EQ(filter.checkPacket(&txt, 0, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);   // content rule untouched
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(2)->hits, 1u);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
}

TEST_F(FilterTest, GrpDataForwardRuleHonoursChanIgnoresSenderText) {
  // GRP_DATA has no parseable sender: the sender predicate can't match, so
  // the rule is skipped even though the channel matches
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  mesh::Packet pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_DATA, 20);
  uint8_t raw[] = { 0, 0, 0, 0, 'x' };   // not even parsed for data
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_DATA,
                                channelFromStore(filter, storeIdx(filter, "#foo")),
                                raw, sizeof(raw), nullptr),
            FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
}

TEST_F(FilterTest, LimiterStillAppliesAfterForward) {
  // forward short-circuits the rule list only — never the advert rate limiter
  expectOk(filter, "add type=advert action=forward");
  filter.setAdvertRatelimit(48);
  uint8_t key[4] = { 0x21, 0x22, 0x23, 0x24 };
  auto pkt = makeAdvert(key);
  EXPECT_EQ(forwardPacket(filter, pkt, 1000), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  pkt.transport_codes[0] = 7;
  EXPECT_EQ(forwardPacket(filter, pkt, 2000), FILTER_ACT_DROP);   // limiter wins
  EXPECT_EQ(filter.getLimiterDrops(), 1u);
  EXPECT_EQ(filter.getRule(0)->hits, 2u);   // one scan per received advert (single pass)
}

TEST_F(FilterTest, LimiterUnaffectedByForwardOnGroupPackets) {
  // group traffic never touches the advert rate limiter (payload-type guard)
  expectOk(filter, "add type=txt action=forward");
  filter.setAdvertRatelimit(48);
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_FORWARD);   // stash consumed
  EXPECT_EQ(filter.getAdvertCacheCount(), 0);
}

// ---------------------------------------------------------------- verdict stash handoff

TEST_F(FilterTest, StashConsumedOnceNoDoubleHits) {
  // a packet-level rule matching a decrypted group packet is counted once at
  // content time; checkPacket() serves the stashed verdict without rescanning
  expectOk(filter, "add type=txt");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
}

TEST_F(FilterTest, StashCarriesAllowVerdict) {
  // even an allow verdict is stashed: no surprise packet-level drop later
  expectOk(filter, "add type=advert");   // matches nothing here
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "Public", "Alice", "hi"), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.checkPacket(&pkt, 0, nullptr), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getRule(0)->hits, 0u);   // not rescanned
}

TEST_F(FilterTest, DropVerdictStashLingers) {
  // a content drop makes core mark the packet DoNotRetransmit, so checkPacket
  // is never called for it; the next, different packet must clear the stale
  // stash by pointer mismatch and be scanned normally
  expectOk(filter, "add sender=^Alice");   // content drop
  expectOk(filter, "add type=advert");     // packet-level drop for the next pkt
  mesh::Packet a;
  EXPECT_EQ(contentCheck(filter, a, "Public", "Alice", "hi"), FILTER_ACT_DROP);
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT, 64, 1, 2);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);   // scanned
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, StashStaleByPointerAndHash) {
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");   // content rule
  expectOk(filter, "add chanhash=AA");                               // packet-level drop
  mesh::Packet a, b;

  // different pointer: stash cleared, normal scan (rule 1 matches)
  ASSERT_EQ(contentCheck(filter, a, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  b = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  b.payload[0] = 0xAA;
  EXPECT_EQ(filter.checkPacket(&b, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);

  // same buffer, same bytes (the real relay flow): stash consumed at any age
  ASSERT_EQ(contentCheck(filter, a, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);

  // same buffer re-used by the pool with different content: stale, scan
  ASSERT_EQ(contentCheck(filter, a, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  a.payload[0] = 0xAA;
  EXPECT_EQ(filter.checkPacket(&a, 0, nullptr), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(1)->hits, 2u);
}

TEST_F(FilterTest, StashClearedOnNewSequence) {
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");   // rule 0
  expectOk(filter, "add chan=#foo");                                 // rule 1 (drop)
  mesh::Packet a, b;

  // forward-then-drop: b's drop stash replaces a's forward stash; a is never
  // handed to checkPacket (dropped packets aren't relayed), and b's verdict
  // is the one served
  ASSERT_EQ(contentCheck(filter, a, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  ASSERT_EQ(contentCheck(filter, b, "#foo", "Bob", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.checkPacket(&b, 0, nullptr), FILTER_ACT_DROP);

  // drop-then-forward: the lingering drop stash is overwritten before it can
  // mis-serve the next packet
  ASSERT_EQ(contentCheck(filter, a, "#foo", "Bob", "hi"), FILTER_ACT_DROP);
  ASSERT_EQ(contentCheck(filter, b, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.checkPacket(&b, 0, nullptr), FILTER_ACT_FORWARD);
  EXPECT_EQ(filter.getRule(0)->hits, 2u);   // Alice matched twice
  EXPECT_EQ(filter.getRule(1)->hits, 2u);   // Bob matched twice
}

// ---------------------------------------------------------------- rename (logonly -> forward)

TEST_F(FilterTest, LogonlyKeywordRejected) {
  EXPECT_EQ(cli(filter, "add sender=x action=logonly"), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 0);   // rolled back, no half rule
}

TEST_F(FilterTest, LegacyByteLoadsAsForward) {
  // action byte 2 on disk (written by pre-rename firmware as logonly) loads,
  // evaluates, and displays as forward — the value was reused, not remapped
  ASSERT_EQ(cli(filter, "add sender=^Alice action=forward"), "OK - rule 0 added");
  filter.save(&fs);
  ASSERT_EQ(fs.files[CFG_FILE][8], 2);   // the record's action byte carries value 2

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 1);
  EXPECT_EQ(restored.getRule(0)->action, 2);
  auto payload = makeGroupText("Alice", "hi");
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  EXPECT_EQ(restored.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(restored, 0),
                                  payload.data, payload.len, nullptr),
            FILTER_ACT_FORWARD);
  EXPECT_EQ(cli(restored, "get 0").find("forward sender=^Alice"), 0);

  // byte-identical to the same rule added via the new CLI
  NativeFS fs2;
  FilterRules fresh;
  fresh.begin(&fs2);
  expectOk(fresh, "add sender=^Alice action=forward");
  fresh.save(&fs2);
  EXPECT_EQ(fs2.files[CFG_FILE], fs.files[CFG_FILE]);
}

TEST_F(FilterTest, ListAndGetShowForward) {
  expectOk(filter, "add sender=^Alice action=forward");
  EXPECT_EQ(cli(filter, "list"), "0: forward sender=^Alice");   // readable, no L/code
  EXPECT_EQ(cli(filter, "get 0").find("forward sender=^Alice"), 0);
}

// ---------------------------------------------------------------- filter move

TEST_F(FilterTest, MoveForwardAndBackward) {
  expectOk(filter, "add hops=11");
  expectOk(filter, "add hops=22");
  expectOk(filter, "add hops=33");
  ASSERT_EQ(cli(filter, "move 0 2"), "OK - rule 0 moved to 2");   // rule ends up AT index 2
  EXPECT_EQ(filter.getRule(0)->hops.lo, 22);
  EXPECT_EQ(filter.getRule(1)->hops.lo, 33);
  EXPECT_EQ(filter.getRule(2)->hops.lo, 11);
  ASSERT_EQ(cli(filter, "move 2 0"), "OK - rule 2 moved to 0");
  EXPECT_EQ(filter.getRule(0)->hops.lo, 11);
  EXPECT_EQ(filter.getRule(1)->hops.lo, 22);
  EXPECT_EQ(filter.getRule(2)->hops.lo, 33);
}

TEST_F(FilterTest, MoveRejects) {
  EXPECT_EQ(cli(filter, "move 0 1"), "Err - not found");   // empty list
  expectOk(filter, "add hops=1");
  EXPECT_EQ(cli(filter, "move 0 0"), "Err - value");   // no-op rejected
  EXPECT_EQ(cli(filter, "move 0 1"), "Err - not found");
  EXPECT_EQ(cli(filter, "move 1 0"), "Err - not found");
  EXPECT_EQ(cli(filter, "move -1 0").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "move 0 -1").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "move 0x1 0").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "move 0 99999").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "move 99999999999999 0").substr(0, 5), "Err -");
  EXPECT_EQ(cli(filter, "move").substr(0, 5), "Err -");       // missing args
  EXPECT_EQ(cli(filter, "move 0").substr(0, 5), "Err -");     // missing target
  EXPECT_EQ(filter.getRule(0)->hops.lo, 1);   // untouched by the rejects
  EXPECT_EQ(filter.getNumRules(), 1);
}

TEST_F(FilterTest, MoveCarriesHits) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=txt");
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  filter.checkPacket(&adv, 0, nullptr);
  ASSERT_EQ(filter.getRule(0)->hits, 1u);
  ASSERT_EQ(cli(filter, "move 0 1"), "OK - rule 0 moved to 1");
  EXPECT_EQ(filter.getRule(1)->hits, 1u);   // hits travel with the rule, not the slot
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  filter.resetStats();
  EXPECT_EQ(filter.getRule(0)->hits, 0u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, MovePersistsOrder) {
  expectOk(filter, "add hops=11");
  expectOk(filter, "add hops=22");
  filter.getRule(1)->hits = 42;   // hits are RAM-only
  ASSERT_EQ(cli(filter, "move 1 0"), "OK - rule 1 moved to 0");
  filter.save(&fs);
  EXPECT_EQ(fs.files[CFG_FILE][0], CFG_VERSION);   // config version byte unchanged

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 2);
  EXPECT_EQ(restored.getRule(0)->hops.lo, 22);
  EXPECT_EQ(restored.getRule(1)->hops.lo, 11);
  EXPECT_EQ(restored.getRule(0)->hits, 0u);   // still never persisted
}

TEST_F(FilterTest, MoveLeavesChanMasksAlone) {
  // masks index the channel store, not rule slots: remap + move compose
  expectOk(filter, "chan add #a");
  expectOk(filter, "chan add #b");
  expectOk(filter, "chan add #c");
  ASSERT_EQ(cli(filter, "add chan=#a,#b,#c"), "OK - rule 0 added");   // mask 0x0E
  ASSERT_EQ(cli(filter, "add chan=#b"), "OK - rule 1 added");         // mask 0x04
  ASSERT_EQ(cli(filter, "chan del #a"), "OK - chan #a deleted");      // remap: #b=1, #c=2
  ASSERT_EQ(cli(filter, "move 0 1"), "OK - rule 0 moved to 1");
  EXPECT_EQ(filter.getRule(0)->chan_mask, 0x02);   // #b (was rule 1)
  EXPECT_EQ(filter.getRule(1)->chan_mask, 0x06);   // #b,#c (was rule 0)
  int b_idx = storeIdx(filter, "#b");
  ASSERT_GE(b_idx, 0);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, 20);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, channelFromStore(filter, b_idx),
                                nullptr, 0, nullptr),
            FILTER_ACT_DROP);   // still matches the same named channel
}

TEST_F(FilterTest, MoveChangesVerdicts) {
  // moving the forward exception behind the channel drop flips a previously
  // protected packet to dropped (end-to-end semantic check)
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add chan=#foo");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  ASSERT_EQ(cli(filter, "move 0 1"), "OK - rule 0 moved to 1");   // drop now first
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_DROP);
}

// ---------------------------------------------------------------- filter insert / replace

TEST_F(FilterTest, InsertAtPosition) {
  expectOk(filter, "add hops=11");
  expectOk(filter, "add hops=22");
  expectOk(filter, "add hops=33");
  ASSERT_EQ(cli(filter, "insert 1 hops=15"), "OK - rule 1 inserted");
  ASSERT_EQ(filter.getNumRules(), 4);
  EXPECT_EQ(filter.getRule(0)->hops.lo, 11);
  EXPECT_EQ(filter.getRule(1)->hops.lo, 15);
  EXPECT_EQ(filter.getRule(2)->hops.lo, 22);
  EXPECT_EQ(filter.getRule(3)->hops.lo, 33);

  ASSERT_EQ(cli(filter, "insert 4 hops=44"), "OK - rule 4 inserted");
  EXPECT_EQ(filter.getRule(4)->hops.lo, 44);

  ASSERT_EQ(cli(filter, "insert 0 hops=0"), "OK - rule 0 inserted");
  EXPECT_EQ(filter.getRule(0)->hops.lo, 0);
  EXPECT_EQ(filter.getRule(1)->hops.lo, 11);
  EXPECT_EQ(filter.getNumRules(), 6);
}

TEST_F(FilterTest, InsertWithoutConditionsIsCatchAllDrop) {
  ASSERT_EQ(cli(filter, "insert 0"), "OK - rule 0 inserted");
  ASSERT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(filter.getRule(0)->action, FILTER_ACT_DROP);
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, InsertPlacesRuleBeforeExisting) {
  expectOk(filter, "add chan=#foo");   // catch-all drop at 0
  ASSERT_EQ(cli(filter, "insert 0 chan=#foo sender=^Alice$ action=forward"),
            "OK - rule 0 inserted");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Bob", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 1u);
}

TEST_F(FilterTest, InsertCarriesStateWithShiftedRules) {
  expectOk(filter, "add type=advert");
  expectOk(filter, "add type=txt");
  filter.getRule(0)->hits = 3;
  filter.getRule(1)->hits = 7;
  filter.getRule(1)->throttle_last_ms = 42;
  ASSERT_EQ(cli(filter, "insert 0 type=data"), "OK - rule 0 inserted");
  EXPECT_EQ(filter.getRule(0)->hits, 0u);   // new rule: fresh counters
  EXPECT_EQ(filter.getRule(1)->hits, 3u);   // existing rules keep their state
  EXPECT_EQ(filter.getRule(2)->hits, 7u);
  EXPECT_EQ(filter.getRule(2)->throttle_last_ms, 42u);
  EXPECT_EQ(filter.getRule(1)->type_mask, FILTER_TYPE_ADVERT);
  EXPECT_EQ(filter.getRule(2)->type_mask, FILTER_TYPE_GRP_TXT);
}

TEST_F(FilterTest, InsertRejects) {
  EXPECT_EQ(cli(filter, "insert 1 type=advert"), "Err - range");   // empty list: only 0
  EXPECT_EQ(cli(filter, "insert"), "Err - value");
  EXPECT_EQ(cli(filter, "insert abc type=advert"), "Err - value");
  EXPECT_EQ(cli(filter, "insert -1 type=advert"), "Err - value");
  EXPECT_EQ(cli(filter, "insert 0x1 type=advert"), "Err - value");
  EXPECT_EQ(cli(filter, "insert 99999 type=advert"), "Err - range");
  EXPECT_EQ(filter.getNumRules(), 0);

  expectOk(filter, "add hops=7");
  EXPECT_EQ(cli(filter, "insert 0 chan=#leaky type=wat"), "Err - not found");
  EXPECT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(filter.getRule(0)->hops.lo, 7);
  EXPECT_EQ(filter.getNumChannels(), 1);   // only Public
  EXPECT_EQ(filter.findChannel("#leaky"), nullptr);

  EXPECT_EQ(cli(filter, "insert 0 type=advert junk"), "Err - value");
  EXPECT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(filter.getRule(0)->hops.lo, 7);
}

TEST_F(FilterTest, InsertRejectsWhenFull) {
  for (int i = 0; i < FILTER_MAX_RULES; i++) expectOk(filter, "add hops=1");
  EXPECT_EQ(cli(filter, "insert 0 type=advert"), "Err - full");
  EXPECT_EQ(filter.getNumRules(), FILTER_MAX_RULES);
  EXPECT_EQ(filter.getRule(0)->hops.lo, 1);
}

TEST_F(FilterTest, ReplaceInPlace) {
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add type=txt");
  expectOk(filter, "add type=advert");
  filter.getRule(0)->hits = 4;
  filter.getRule(1)->hits = 5;
  filter.getRule(1)->throttle = 60;
  filter.getRule(1)->throttle_last_ms = 99;
  filter.getRule(1)->throttle_seen = true;
  filter.getRule(1)->throttle_pass = 2;
  filter.getRule(1)->air_ms = 123;
  filter.getRule(1)->enabled = false;

  ASSERT_EQ(cli(filter, "replace 1 chan=#bar sender=^Bob$ throttle=30"),
            "OK - rule 1 replaced");
  ASSERT_EQ(filter.getNumRules(), 3);
  FilterRule* r = filter.getRule(1);
  EXPECT_TRUE(r->enabled);
  EXPECT_EQ(r->type_mask, 0);   // old type=txt is gone, not merged
  EXPECT_EQ(r->route_mask, 0);
  EXPECT_EQ(r->chan_flags, FILTER_CHANFLG_MASK_SET);
  EXPECT_NE(filter.findChannel("#bar"), nullptr);   // auto-provisioned like add
  EXPECT_STREQ(r->sender, "^Bob$");
  EXPECT_EQ(r->throttle, 30);
  EXPECT_EQ(r->hits, 0u);
  EXPECT_EQ(r->air_ms, 0u);
  EXPECT_EQ(r->throttle_pass, 0u);
  EXPECT_FALSE(r->throttle_seen);
  EXPECT_EQ(r->throttle_last_ms, 0u);

  // neighbours keep their content and state
  EXPECT_EQ(filter.getRule(0)->hits, 4u);
  EXPECT_STREQ(filter.getRule(0)->sender, "^Alice$");
  EXPECT_EQ(filter.getRule(2)->type_mask, FILTER_TYPE_ADVERT);

  std::string get = cli(filter, "get 1");
  EXPECT_NE(get.find("sender=^Bob$"), std::string::npos);
  EXPECT_EQ(get.find("type=txt"), std::string::npos);
}

TEST_F(FilterTest, ReplaceWithoutConditionsIsCatchAllDrop) {
  expectOk(filter, "add type=advert");
  ASSERT_EQ(cli(filter, "replace 0"), "OK - rule 0 replaced");
  EXPECT_EQ(filter.getRule(0)->type_mask, 0);
  EXPECT_EQ(filter.getRule(0)->action, FILTER_ACT_DROP);
  auto adv = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_ADVERT);
  EXPECT_EQ(filter.checkPacket(&adv, 0, nullptr), FILTER_ACT_DROP);
}

TEST_F(FilterTest, ReplaceChangesVerdict) {
  expectOk(filter, "add chan=#foo sender=^Alice$ action=forward");
  expectOk(filter, "add chan=#foo");
  mesh::Packet pkt;
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_FORWARD);
  ASSERT_EQ(cli(filter, "replace 0 chan=#foo"), "OK - rule 0 replaced");
  EXPECT_EQ(contentCheck(filter, pkt, "#foo", "Alice", "hi"), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getRule(0)->hits, 1u);
  EXPECT_EQ(filter.getRule(1)->hits, 0u);
}

TEST_F(FilterTest, ReplaceRejects) {
  EXPECT_EQ(cli(filter, "replace 0 type=advert"), "Err - not found");
  expectOk(filter, "add type=advert");
  EXPECT_EQ(cli(filter, "replace"), "Err - value");
  EXPECT_EQ(cli(filter, "replace abc type=txt"), "Err - value");
  EXPECT_EQ(cli(filter, "replace 1 type=txt"), "Err - not found");
  EXPECT_EQ(cli(filter, "replace -1 type=txt"), "Err - value");
  EXPECT_EQ(cli(filter, "replace 0x1 type=txt"), "Err - value");

  EXPECT_EQ(cli(filter, "replace 0 chan=#leaky type=wat"), "Err - not found");
  EXPECT_EQ(filter.getNumRules(), 1);
  EXPECT_EQ(filter.getRule(0)->type_mask, FILTER_TYPE_ADVERT);
  EXPECT_STREQ(filter.getRule(0)->sender, "");
  EXPECT_EQ(filter.getNumChannels(), 1);   // only Public
  EXPECT_EQ(filter.findChannel("#leaky"), nullptr);

  EXPECT_EQ(cli(filter, "replace 0 type=advert sender=^Bot$"), "Err - value");
  EXPECT_EQ(filter.getRule(0)->type_mask, FILTER_TYPE_ADVERT);
  EXPECT_STREQ(filter.getRule(0)->sender, "");
}

TEST_F(FilterTest, ReplaceWorksWhenFull) {
  for (int i = 0; i < FILTER_MAX_RULES; i++) expectOk(filter, "add hops=1");
  ASSERT_EQ(cli(filter, "replace 31 hops=9"), "OK - rule 31 replaced");
  EXPECT_EQ(filter.getNumRules(), FILTER_MAX_RULES);
  EXPECT_EQ(filter.getRule(31)->hops.lo, 9);
  EXPECT_EQ(filter.getRule(30)->hops.lo, 1);
}

TEST_F(FilterTest, InsertReplacePersistOrderAndContent) {
  expectOk(filter, "add hops=11");
  expectOk(filter, "add hops=33");
  ASSERT_EQ(cli(filter, "insert 1 hops=22"), "OK - rule 1 inserted");
  ASSERT_EQ(cli(filter, "replace 0 hops=44"), "OK - rule 0 replaced");
  filter.save(&fs);
  EXPECT_EQ(fs.files[CFG_FILE][0], CFG_VERSION);

  FilterRules restored;
  restored.begin(&fs);
  ASSERT_EQ(restored.getNumRules(), 3);
  EXPECT_EQ(restored.getRule(0)->hops.lo, 44);
  EXPECT_EQ(restored.getRule(1)->hops.lo, 22);
  EXPECT_EQ(restored.getRule(2)->hops.lo, 33);
}

// ---------------------------------------------------------------- dead-pair backoff

static mesh::Packet deadPairReq(uint8_t dst, uint8_t src) {
  mesh::Packet p = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_REQ, 20);
  p.payload[0] = dst;
  p.payload[1] = src;
  return p;
}

TEST_F(FilterTest, DeadPairCliDefaultsAndToggle) {
  EXPECT_FALSE(filter.isDeadPairEnabled());
  EXPECT_EQ(cli(filter, "deadpair"),
            "off; pairs 0/128; dead 0; sweepers 0; refused req 0 anon 0 sweep 0; probes 0; timed out 0");
  EXPECT_EQ(cli(filter, "deadpair on"), "OK - deadpair on");
  EXPECT_TRUE(filter.isDeadPairEnabled());
  EXPECT_TRUE(filter.deadPairActive());
  EXPECT_EQ(cli(filter, "deadpair off"), "OK - deadpair off");
  EXPECT_FALSE(filter.isDeadPairEnabled());
  EXPECT_FALSE(filter.deadPairActive());
  EXPECT_EQ(cli(filter, "deadpair bad"), "Err - usage");
  EXPECT_EQ(cli(filter, "deadpair dead"), "Err - usage");
  EXPECT_EQ(cli(filter, "deadpair clear junk"), "Err - usage");
}

TEST_F(FilterTest, DeadPairRefusesAfterTwoHoursAndBillsAirtime) {
  ASSERT_EQ(cli(filter, "deadpair on"), "OK - deadpair on");
  mesh::Packet p = deadPairReq(0x80, 0xB1);
  for (int i = 0; i < 8; i++) {
    uint32_t now = (uint32_t)i * 5u * 60000u;
    EXPECT_FALSE(filter.checkDeadPairRequest(&p, now, 0x42, 0));
  }
  EXPECT_EQ(filter.deadPairs().numDead(), 0);
  EXPECT_FALSE(filter.checkDeadPairRequest(&p, 120u * 60000u, 0x42, 0));   // probe
  EXPECT_EQ(filter.deadPairs().numDead(), 1);
  EXPECT_EQ(filter.deadPairs().probes(), 1u);
  EXPECT_TRUE(filter.checkDeadPairRequest(&p, 121u * 60000u, 0x42, 250));  // refused, billed
  EXPECT_TRUE(filter.checkDeadPairRequest(&p, 122u * 60000u, 0x42, 0));    // refused
  EXPECT_EQ(filter.deadPairs().refusedReq(), 2u);
  EXPECT_EQ(filter.getAirSavedMs(), 250u);
  g_mock_millis = 122u * 60000u;
  EXPECT_EQ(cli(filter, "deadpair status"),
            "on; pairs 1/128; dead 1; sweepers 0; refused req 2 anon 0 sweep 0; probes 1; timed out 0");

  // Stats reset clears counters but keeps the learned pair.
  EXPECT_EQ(cli(filter, "stats reset"), "OK - filter stats reset");
  EXPECT_EQ(cli(filter, "deadpair status"),
            "on; pairs 1/128; dead 1; sweepers 0; refused req 0 anon 0 sweep 0; probes 0; timed out 0");
  EXPECT_EQ(filter.getAirSavedMs(), 0u);
  EXPECT_EQ(cli(filter, "deadpair clear"), "OK - deadpair cleared");
  EXPECT_EQ(cli(filter, "deadpair status"),
            "on; pairs 0/128; dead 0; sweepers 0; refused req 0 anon 0 sweep 0; probes 0; timed out 0");
}

TEST_F(FilterTest, DeadPairReplyRevivesThroughFilterHook) {
  ASSERT_EQ(cli(filter, "deadpair on"), "OK - deadpair on");
  mesh::Packet p = deadPairReq(0x80, 0xB1);
  for (int i = 0; i < 10; i++) {
    filter.checkDeadPairRequest(&p, (uint32_t)i * 15u * 60000u, 0x42, 0);
  }
  ASSERT_EQ(filter.deadPairs().numDead(), 1);
  mesh::Packet r = makePacket(ROUTE_TYPE_DIRECT, PAYLOAD_TYPE_RESPONSE, 20);
  r.payload[0] = 0xB1;
  r.payload[1] = 0x80;
  filter.noteDeadPairReply(&r, 170u * 60000u);
  EXPECT_EQ(filter.deadPairs().numDead(), 0);
  EXPECT_FALSE(filter.checkDeadPairRequest(&p, 170u * 60000u, 0x42, 0));
}

TEST_F(FilterTest, DeadPairRunsWhileRulesOff) {
  mesh::Packet p = deadPairReq(0x80, 0xB1);
  for (int i = 0; i < 10; i++) {
    filter.checkDeadPairRequest(&p, (uint32_t)i * 15u * 60000u, 0x42, 0);
  }
  EXPECT_EQ(filter.deadPairs().numUsed(), 0);   // deadpair off: no learning

  // The rules switch does not gate deadpair: learning continues with the
  // rules off, and only the deadpair switch stops it.
  ASSERT_EQ(cli(filter, "deadpair on"), "OK - deadpair on");
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  EXPECT_TRUE(filter.deadPairActive());
  for (int i = 0; i < 10; i++) {
    filter.checkDeadPairRequest(&p, (200u + (uint32_t)i * 15u) * 60000u, 0x42, 0);
  }
  EXPECT_EQ(filter.deadPairs().numUsed(), 1);

  ASSERT_EQ(cli(filter, "on"), "OK - filter on");
  EXPECT_TRUE(filter.deadPairActive());
  ASSERT_EQ(cli(filter, "deadpair off"), "OK - deadpair off");
  const uint32_t streak = filter.deadPairs().slot(0).streak;
  filter.checkDeadPairRequest(&p, 400u * 60000u, 0x42, 0);
  EXPECT_EQ(filter.deadPairs().slot(0).streak, streak);
}

// ============================================================
// UNIT TESTS: spam scorer integration (filter spam CLI + checkContent)
// ============================================================

static void prewarmSpamScorer(FilterRules& filter, uint32_t now_s) {
  filter.spamScorer().setMode(SpamScorer::MODE_SHADOW, now_s);
  for (int i = 0; i < 130; i++) {
    char name[16];
    snprintf(name, sizeof(name), "Warm%03d", i);
    filter.spamScorer().evaluate(now_s, (uint8_t)(1 + (i % 40)), 0x7A,
                                 name, strlen(name), "Hi", 2);
  }
  filter.resetSpamCounters();
}

static uint8_t sendSpamText(FilterRules& filter, const char* sender, const char* text,
                            uint32_t now_s) {
  g_mock_millis = now_s * 1000u;
  auto payload = makeGroupText(sender, text);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  return filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                             payload.len, nullptr);
}

TEST_F(FilterTest, SpamCliDefaultsAndCommands) {
  g_mock_millis = 0;
  EXPECT_EQ(cli(filter, "spam"),
            "spam off; threshold 80; scored 0; flagged 0; dropped 0");
  EXPECT_EQ(cli(filter, "spam shadow"), "OK - spam shadow");
  EXPECT_EQ(filter.getSpamMode(), SpamScorer::MODE_SHADOW);
  EXPECT_EQ(cli(filter, "spam threshold 70"), "OK - spam threshold 70");
  EXPECT_EQ(filter.getSpamThreshold(), 70);
  EXPECT_EQ(cli(filter, "spam threshold 0"), "Err - range");
  EXPECT_EQ(cli(filter, "spam threshold 101"), "Err - range");
  EXPECT_EQ(cli(filter, "spam wat"), "Err - usage");
  EXPECT_EQ(cli(filter, "spam drop junk"), "Err - usage");
  EXPECT_EQ(cli(filter, "spam reset"), "OK - spam counters reset");
  EXPECT_EQ(cli(filter, "spam drop"), "OK - spam drop");
  EXPECT_NE(cli(filter, "spam").find("spam drop; threshold 70;"), std::string::npos);
  EXPECT_NE(cli(filter, "spam").find("warming up"), std::string::npos);
  EXPECT_EQ(cli(filter, "spam off"), "OK - spam off");
  EXPECT_EQ(filter.getSpamMode(), SpamScorer::MODE_OFF);
  EXPECT_EQ(cli(filter, "spam").find("warming"), std::string::npos);
}

TEST_F(FilterTest, SpamStatusReportsTimeWarmedUp) {
  g_mock_millis = 0;
  ASSERT_EQ(cli(filter, "spam shadow"), "OK - spam shadow");
  g_mock_millis = (SPAM_WARMUP_S + 60u) * 1000u;
  std::string status = cli(filter, "spam");
  EXPECT_NE(status.find("warmed up"), std::string::npos);
  EXPECT_EQ(status.find("warming up"), std::string::npos);
}

TEST_F(FilterTest, SpamDropUsesContentHookWithNoRules) {
  const uint32_t t0 = 1000000u;
  g_mock_millis = t0 * 1000u;
  prewarmSpamScorer(filter, t0);
  ASSERT_EQ(filter.getNumRules(), 0);
  ASSERT_EQ(cli(filter, "spam drop"), "OK - spam drop");
  const char* line = "Free solar panel quote today visit example.com now";
  EXPECT_EQ(sendSpamText(filter, "AliceNew", line, t0 + 100), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "BobNew", line, t0 + 130), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "CaraNew", line, t0 + 160), FILTER_ACT_DROP);
  EXPECT_EQ(filter.getSpamDropped(), 1u);
  EXPECT_GE(filter.getSpamFlagged(), 1u);
  EXPECT_GE(filter.getSpamScored(), 3u);
}

TEST_F(FilterTest, SpamShadowCountsButNeverDrops) {
  const uint32_t t0 = 2000000u;
  g_mock_millis = t0 * 1000u;
  prewarmSpamScorer(filter, t0);
  ASSERT_EQ(cli(filter, "spam shadow"), "OK - spam shadow");
  const char* line = "Free solar panel quote today visit example.com now";
  EXPECT_EQ(sendSpamText(filter, "AliceNew", line, t0 + 100), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "BobNew", line, t0 + 130), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "CaraNew", line, t0 + 160), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getSpamDropped(), 0u);
  EXPECT_GE(filter.getSpamFlagged(), 1u);
}

TEST_F(FilterTest, SpamLosesToForwardRuleAndRunsWhileRulesOff) {
  const uint32_t t0 = 3000000u;
  g_mock_millis = t0 * 1000u;
  prewarmSpamScorer(filter, t0);
  ASSERT_EQ(cli(filter, "spam drop"), "OK - spam drop");
  const char* line = "Free solar panel quote today visit example.com now";
  EXPECT_EQ(sendSpamText(filter, "AliceNew", line, t0 + 100), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "BobNew", line, t0 + 130), FILTER_ACT_ALLOW);
  EXPECT_EQ(sendSpamText(filter, "CaraNew", line, t0 + 160), FILTER_ACT_DROP);

  // A manual forward rule wins over the scorer even though it scores 100.
  ASSERT_EQ(cli(filter, "add sender=^j7k9p2ab$ action=forward"), "OK - rule 0 added");
  g_mock_millis = (t0 + 190u) * 1000u;
  auto payload = makeGroupText("j7k9p2ab", line);
  auto pkt = makePacket(ROUTE_TYPE_FLOOD, PAYLOAD_TYPE_GRP_TXT, payload.len);
  auto chan = channelFromStore(filter, 0);
  EXPECT_EQ(filter.checkContent(&pkt, PAYLOAD_TYPE_GRP_TXT, chan, payload.data,
                                payload.len, nullptr),
            FILTER_ACT_FORWARD);
  uint32_t droppedBefore = filter.getSpamDropped();
  EXPECT_EQ(droppedBefore, 1u);

  // With the rules off the forward rule no longer shields the packet, but
  // the scorer still runs on its own mode and drops the flagged line.
  ASSERT_EQ(cli(filter, "off"), "OK - filter off");
  uint32_t scoredBefore = filter.getSpamScored();
  EXPECT_EQ(sendSpamText(filter, "NewNameZZ", line, t0 + 220), FILTER_ACT_DROP);
  EXPECT_GT(filter.getSpamScored(), scoredBefore);

  // The scorer's own off switch is what stops it.
  ASSERT_EQ(cli(filter, "spam off"), "OK - spam off");
  scoredBefore = filter.getSpamScored();
  EXPECT_EQ(sendSpamText(filter, "QuietName", line, t0 + 250), FILTER_ACT_ALLOW);
  EXPECT_EQ(filter.getSpamScored(), scoredBefore);
}

int main(int argc, char **argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
