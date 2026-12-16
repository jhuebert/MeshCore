// CliUtil.h: small helpers shared by the simple_repeater fork's CLI command
// handlers. Fork-owned code; keeping the tokenizer and the reply writer in one
// place guarantees every CLI parses input and builds replies identically. New
// CLI helpers belong here, not in a handler.
//
// The implementation lives in CliUtil.cpp so every handler shares one compiled
// copy instead of inlining the same parsing and reply code into each object.

#ifndef _CLI_UTIL_H
#define _CLI_UTIL_H

#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// split the next space-separated token off in place; spaces inside double
// quotes stay part of the token and the quote characters themselves are
// stripped (callers taking regex values reject an odd quote count for a
// clean error instead of silently swallowing the tokens that follow)
char* nextToken(char** p);

// Copy a command tail (everything after the verb) into a scratch buffer for
// nextToken() to consume in place. Returns false if the command does not fit.
//
// Reporting the overflow matters: truncating a command and then acting on the
// prefix is safe memory, but not safe policy: `filter chan add name <psk>...`
// cut short would store a mangled name. A command that does not fit is refused
// whole.
bool cliCopyCommand(char* buf, size_t sz, const char* command);

// A fork reply writer never fills more than CLI_REPLY_MAX bytes (one-liners via
// snprintf(reply, CLI_REPLY_MAX, ...), staged output via CliBuf), never
// MAX_PACKET_PAYLOAD.
//
// CLI_REPLY_MAX is 157, three short of the 160-byte buffers those replies are
// written into (main.cpp's serial and ethernet `char reply[160]`; the mesh
// remote CLI's `&temp[5]` of a `uint8_t temp[166]` leaves 161). The missing
// three bytes are the core's companion-radio CLI form ("xx|command"): it
// copies that prefix back in front of the reply and then moves the pointer, so
// the handler writes a whole reply after it, into a buffer the fork does not
// own. Keeping the prefix's room here means no fork reply can overrun the
// smallest of them.
#define CLI_REPLY_MAX 157
#define CLI_REPLY_PREFIX_LEN 3
#define CLI_REPLY_BUFFER_MAX (CLI_REPLY_MAX + CLI_REPLY_PREFIX_LEN)
// the smallest upstream reply buffer: a prefixed fork reply must fit it
static_assert(CLI_REPLY_BUFFER_MAX <= 160,
              "a prefixed fork reply must fit the upstream CLI reply buffer");

// Refuse a trailing token the command form does not take. Silently ignoring
// the tail turns a typo into a no-op that still replies OK, which is the worst
// failure mode a management command can have: `filter off junk` would report
// success while doing something the user did not ask for, or the opposite.
// Call this BEFORE any side effect.
bool cliNoExtra(char* p, char* reply);

// Cut a reply to at most `room` bytes (NUL included) and mark the cut, so a
// reply that does not fit says so instead of ending in silence. The text before
// the cut is kept exactly as it was, a line the cut landed inside stays
// visible, with nothing inserted into it, and the reply ends with "...".
//
// One marker, at the very end, and nothing else: nothing follows it, so "..."
// needs no second form to say where the cut landed. The tightest budget the
// fork has is the fleet's packet room (what a node name and a job key leave).
//
// `dst` must have room for `room` bytes; with no room nothing is written.
void cliCutReply(char* dst, size_t room, const char* src);

// A bounded, allocation-free builder for a fixed buffer, the one reply writer
// the fork's CLIs share. The caller asks the builder how much room is left
// instead of tracking a write pointer and a count, and a write that does not
// fit is dropped instead of overrunning the buffer.
//
// The buffer is the caller's: no heap, no copy-in. `cap` includes the NUL.
class CliBuf {
public:
  CliBuf(char* buf, size_t cap)
      : _start(buf), _out(buf), _remain(cap > (size_t)INT_MAX ? INT_MAX : (int)cap) {}

  // Append a formatted string. Never writes past the buffer.
  void add(const char* fmt, ...);
  void addStr(const char* s);

  // Append `src`, cut to at most `limit` bytes (NUL included) and marked: a
  // reply that does not fit ends with "..." instead of ending in silence.
  // `limit` is further clamped to the room the buffer has left.
  void addCut(const char* src, size_t limit);

  // The room left, NUL included: 0 when nothing more fits.
  int remain() const { return _remain; }
  size_t len() const { return (size_t)(_out - _start); }
  const char* c_str() const { return _start; }

private:
  char* _start;
  char* _out;
  int _remain;
};

// The shared first step of every CLI command: the quotes must balance (or the
// tokeniser would swallow the rest of the line into one value), and the
// command must fit the scratch buffer the tokeniser works in: the tokeniser
// edits its copy in place. Both refusals answer the operator in one place, so
// the CLIs cannot drift apart.
//
// `scratch` is the caller's buffer; on success it holds the copy to tokenise.
bool cliPrepare(const char* command, char* scratch, size_t scratch_sz, char* reply);

// Shared compact replies. Keeping one definition of each reply avoids a fresh
// copy of near-identical text in every command handler's object.
extern const char cliOk[];
extern const char cliErrUsage[];
extern const char cliErrValue[];
extern const char cliErrRange[];
extern const char cliErrName[];
extern const char cliErrPsk[];
extern const char cliErrSha[];
extern const char cliErrFull[];
extern const char cliErrNotFound[];
extern const char cliErrExists[];
extern const char cliErrBusy[];
extern const char cliErrBattery[];
extern const char cliErrState[];
extern const char cliErrUnsupported[];
extern const char cliErrFailed[];

// Write the shared success reply.
void cliReplyOk(char* reply);

// Return `command` after a whole-word match of `verb` and following spaces, or
// NULL when the command does not start with that verb. Keeps top-level
// dispatch to one shared comparison instead of a repeated memcmp block.
const char* cliVerbTail(const char* command, const char* verb);

// True when `text` starts with `prefix`. Both are NUL-terminated.
bool cliStartsWith(const char* text, const char* prefix);

// True when a CLI reply reports a failure.
//
// The fork's own CLIs answer "Err - ...", but the core's CommonCLI has its own
// vocabulary: "Error", "Error, ...", "Error: ...", "ERROR: ...", "ERR: ...",
// "error", "Unknown command", "unknown config: ...". A fleet script runs core
// commands as well as fork ones, and `!ack err` promises "reply only on
// error", so a typo'd command that answers "Unknown command" must not pass
// for a success, or the operator is told the job worked.
//
// The list is a prefix table: a reply is a failure when it starts with one of
// these. Nothing the core answers on success ("OK - ...", a value, a listing)
// starts with one of them.
bool cliIsErrorReply(const char* reply);

// The value after `prefix` in a command, or NULL when the command is not that
// one: the prefix must be followed by a space or the end of the command, so
// "get mqtt.interval" is not a match for the prefix "get mqtt.inter" and
// "get mqtt.intervalx" is not a match for "get mqtt.interval" either.
const char* cliCommandValue(const char* command, const char* prefix);

// A "token" charset shared by !id job keys (CliScript) and fleet tags
// (FleetManager): 1..max_len chars of [A-Za-z0-9._-]. One validator, so the key
// grammar and the tag grammar can never drift apart: a tag is the same kind
// of string a job key is.
bool cliValidToken(const char* s, size_t max_len);

// Hex decoder for PSK entry (16/32-byte keys); PSKs are shared/entered as hex.
// `capacity` is the caller's output buffer: an over-long or odd-length input is
// refused before any byte is written, so a rejected key can never partially
// overwrite a live slot. Returns the decoded byte count, or 0 on any refusal.
int cliDecodeHex(const char* in, size_t in_len, uint8_t* out, size_t capacity);

// The PSK rule every channel key follows: exactly 16 or 32 bytes of hex (32 or
// 64 digits), decoded into the caller's buffer. The filter's channel store and
// the fleet channel both take their key this way, so the rule lives here once;
// each caller keeps its own error wording.
bool cliDecodePskHex(const char* hex, uint8_t* out, size_t capacity, int* out_len);

// Split a decrypted group-text body into "<sender>: <text>". Content is
// sender-controlled, so parse defensively and bounded by len (never strlen()).
// The decrypted block is zero-padded to the packet buffer, so the visible field
// ends at the first NUL: parsing past it would invent a colon (and an empty
// sender) out of padding. `has_text`/`has_sender` report which fields were
// really present, so a caller can tell "no sender field" from "empty text".
// Shared by the filter's text= selectors, the fleet manager's script intake
// and the bot: the definition of "what a message's sender and text are" must
// live in one place, or callers would see different bodies for the same
// message. `text_len`, when given, reports the untruncated text length so a
// caller can reject a message whose tail did not fit in `text`.
void parseGroupText(const uint8_t* data, size_t len, char* sender, size_t sender_sz,
                    char* text, size_t text_sz, bool* has_text, bool* has_sender,
                    size_t* text_len = NULL);

// Is a token entirely ASCII digits (and not empty)? Used alongside
// parseIntRange to tell "digits but out of range" (a value mistake) apart from
// "not a number" (a usage mistake) so the error can say which it was.
bool allDigits(const char* tok);

// Parse a decimal token that must be entirely a number in [lo, hi]: a trailing
// byte ("12x", "0x10"), an empty token and an out-of-range value are all
// refused. Callers keep their own error wording, which is why this only
// answers yes/no. `out` is left untouched unless the whole token parses, so a
// rejected value can never leave a stale one behind.
bool parseIntRange(const char* tok, long lo, long hi, long* out);

// Common command verbs shared across the fork CLIs. Uniform command spelling
// lets every handler use one table lookup instead of repeating string compares.
enum CliVerb : uint8_t {
  CLI_VERB_NONE = 0,
  CLI_VERB_STATUS,
  CLI_VERB_ON,
  CLI_VERB_OFF,
  CLI_VERB_CLEAR,
  CLI_VERB_RESET,
  CLI_VERB_ADD,
  CLI_VERB_DEL,
  CLI_VERB_LIST,
  CLI_VERB_SET,
  CLI_VERB_GET,
};
CliVerb cliVerbId(const char* tok);

// True for an exact "on" or "off" token. `on` is only written on success.
bool cliOnOff(const char* tok, bool& on);

// A small cursor over the mutable command tail a handler already prepared.
// It wraps the tokenizer and the no-extra-token check so handlers do not
// repeat pointer and error boilerplate.
class CliCursor {
  char* p;
public:
  explicit CliCursor(char* params) : p(params) {}
  char* next() { return nextToken(&p); }
  // Return the next token, or NULL after writing the shared usage error.
  char* nextChecked(char* reply);
  bool noExtra(char* reply) { return cliNoExtra(p, reply); }
};

#endif
