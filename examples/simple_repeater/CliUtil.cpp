// CliUtil.cpp: the out-of-line part of the shared fork CLI helpers. Keeping
// tokenization, parsing and reply writing in one compiled copy avoids
// duplicating the same code in every command handler's object.

#include "CliUtil.h"

#include <errno.h>
#include <stdlib.h>

const char cliOk[] = "OK";
const char cliErrUsage[] = "Err - usage";
const char cliErrValue[] = "Err - value";
const char cliErrRange[] = "Err - range";
const char cliErrName[] = "Err - name";
const char cliErrPsk[] = "Err - psk";
const char cliErrSha[] = "Err - sha";
const char cliErrFull[] = "Err - full";
const char cliErrNotFound[] = "Err - not found";
const char cliErrExists[] = "Err - exists";
const char cliErrBusy[] = "Err - busy";
const char cliErrBattery[] = "Err - battery";
const char cliErrState[] = "Err - state";
const char cliErrUnsupported[] = "Err - unsupported";
const char cliErrFailed[] = "Err - failed";

void cliReplyOk(char* reply) {
  strcpy(reply, cliOk);
}

char* CliCursor::nextChecked(char* reply) {
  char* t = nextToken(&p);
  if (t == NULL) strcpy(reply, cliErrUsage);
  return t;
}

namespace {

int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool cliQuotesBalanced(const char* command) {
  int n = 0;
  for (const char* s = command; *s; s++) if (*s == '"') n++;
  return (n % 2) == 0;
}

}  // namespace

char* nextToken(char** p) {
  char* s = *p;
  while (*s == ' ') s++;
  if (*s == 0) { *p = s; return NULL; }
  char* t = s;
  bool inQ = false;
  char* w = s;
  while (*s) {
    if (*s == '"') { inQ = !inQ; s++; continue; }
    if (*s == ' ' && !inQ) break;
    *w++ = *s++;
  }
  // skip the delimiter before terminating, so *s still holds the original byte
  if (*s) s++;
  *w = 0;
  *p = s;
  return t;
}

bool cliCopyCommand(char* buf, size_t sz, const char* command) {
  if (sz == 0) return false;
  size_t n = strlen(command);
  if (n >= sz) return false;
  memcpy(buf, command, n + 1);
  return true;
}

bool cliNoExtra(char* p, char* reply) {
  if (nextToken(&p) != NULL) {
    strcpy(reply, cliErrUsage);
    return false;
  }
  return true;
}

void cliCutReply(char* dst, size_t room, const char* src) {
  const char* marker = "...";     // the one end-of-reply marker
  const size_t marker_len = 3;
  if (room == 0) return;          // no room: write nothing, keep the caller's NUL
  size_t n = strlen(src);
  if (n + 1 <= room) {   // fits: unchanged, byte for byte
    memcpy(dst, src, n + 1);
    return;
  }
  if (room <= marker_len + 1) {   // no room to mark: a plain cut, silently
    memcpy(dst, src, room - 1);
    dst[room - 1] = 0;
    return;
  }
  // reserve the marker's room first: a cut reply has to say so
  size_t keep = room - 1 - marker_len;
  memcpy(dst, src, keep);
  memcpy(dst + keep, marker, marker_len + 1);
}

void CliBuf::add(const char* fmt, ...) {
  if (_remain <= 0) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(_out, (size_t)_remain, fmt, ap);
  va_end(ap);
  if (n < 0) { _remain = 0; return; }
  if (n >= _remain) { _out += _remain - 1; _remain = 0; return; }
  _out += n;
  _remain -= n;
}

void CliBuf::addStr(const char* s) {
  if (_remain <= 0 || s == NULL) return;
  size_t n = strlen(s);
  if (n >= (size_t)_remain) n = (size_t)_remain - 1;
  memcpy(_out, s, n);
  _out += n;
  _remain -= (int)n;
  *_out = 0;
}

void CliBuf::addCut(const char* src, size_t limit) {
  if (_remain <= 0) return;   // no room: nothing is written and nothing is skipped
  if (limit > (size_t)_remain) limit = (size_t)_remain;
  cliCutReply(_out, limit, src);
  size_t wrote = strlen(_out);
  _out += wrote;
  _remain -= (int)wrote;
  if (_remain <= 0) _remain = 0;
}

bool cliPrepare(const char* command, char* scratch, size_t scratch_sz, char* reply) {
  if (!cliQuotesBalanced(command)) {
    strcpy(reply, cliErrUsage);
    return false;
  }
  if (!cliCopyCommand(scratch, scratch_sz, command)) {
    strcpy(reply, cliErrUsage);
    return false;
  }
  return true;
}

const char* cliVerbTail(const char* command, const char* verb) {
  if (command == NULL || verb == NULL) return NULL;
  size_t n = strlen(verb);
  if (strncmp(command, verb, n) != 0) return NULL;
  if (command[n] != 0 && command[n] != ' ') return NULL;
  const char* p = command + n;
  while (*p == ' ') p++;
  return p;
}

bool cliStartsWith(const char* text, const char* prefix) {
  return text && strncmp(text, prefix, strlen(prefix)) == 0;
}

bool cliIsErrorReply(const char* reply) {
  static const char* const kErrorPrefixes[] = {
      "Err",   // the fork's "Err - ...", and the core's "Error", "Error, ..."
      "ERR",   // the core's "ERR: ...", "ERROR: ..."
      "err",   // the core's "error"
      "Unknown command",
      "unknown config: ",
      "Board not supported",
      "Bridge not supported",
      "can't find custom var",
      "Can't find GPS",
      "gps provider not found",
      "gps toggle not found",
      "no custom var",
      "No extra SF configured",
      "Invalid extra SF config",
  };
  if (reply == NULL || reply[0] == 0) return false;
  for (size_t i = 0; i < sizeof(kErrorPrefixes) / sizeof(kErrorPrefixes[0]); i++) {
    if (strncmp(reply, kErrorPrefixes[i], strlen(kErrorPrefixes[i])) == 0) return true;
  }
  return false;
}

const char* cliCommandValue(const char* command, const char* prefix) {
  size_t len = strlen(prefix);
  if (command == NULL || strncmp(command, prefix, len) != 0 ||
      (command[len] && command[len] != ' ')) return nullptr;
  const char* value = command + len;
  while (*value == ' ') value++;
  return value;
}

bool cliValidToken(const char* s, size_t max_len) {
  size_t n = strlen(s);
  if (n == 0 || n > max_len) return false;
  for (const char* c = s; *c; c++) {
    if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
          (*c >= '0' && *c <= '9') || *c == '.' || *c == '_' || *c == '-')) return false;
  }
  return true;
}

int cliDecodeHex(const char* in, size_t in_len, uint8_t* out, size_t capacity) {
  if ((in_len & 1) != 0 || in_len / 2 > capacity) return 0;
  for (size_t i = 0; i < in_len; i += 2) {
    int hi = hexNibble(in[i]), lo = hexNibble(in[i + 1]);
    if (hi < 0 || lo < 0) return 0;
    out[i / 2] = (uint8_t)((hi << 4) | lo);
  }
  return (int)(in_len / 2);
}

bool cliDecodePskHex(const char* hex, uint8_t* out, size_t capacity, int* out_len) {
  size_t hex_len = strlen(hex);
  if (hex_len != 32 && hex_len != 64) return false;
  int len = cliDecodeHex(hex, hex_len, out, capacity);
  if (len != 16 && len != 32) return false;
  *out_len = len;
  return true;
}

void parseGroupText(const uint8_t* data, size_t len, char* sender, size_t sender_sz,
                    char* text, size_t text_sz, bool* has_text, bool* has_sender,
                    size_t* text_len) {
  sender[0] = 0;
  text[0] = 0;
  *has_text = false;
  *has_sender = false;
  if (text_len) *text_len = 0;
  if (len < 5) return;   // too short for ts(4) + txt_type(1)

  const uint8_t* p = data + 5;
  // bounded to the first NUL within the decrypted body: everything after it is
  // padding, not content
  size_t n = 0;
  const uint8_t* term = (const uint8_t*)memchr(p, 0, len - 5);
  if (term != NULL) n = (size_t)(term - p);
  else n = len - 5;

  // The on-air form is "<sender>: <text>". A sender name may itself contain a
  // colon (clients do not all enforce the node-name rule), so split on the
  // first ": " (the separator a sender actually writes) and fall back to a
  // bare ':' only when there is no ": " at all ("Alice:hi"), keeping the
  // historical split for clients that omit the space.
  const uint8_t* colon = NULL;
  for (size_t i = 0; i + 1 < n; i++) {
    if (p[i] == ':' && p[i + 1] == ' ') { colon = &p[i]; break; }
  }
  if (colon == NULL) {
    for (size_t i = 0; i < n; i++) {
      if (p[i] == ':') { colon = &p[i]; break; }
    }
  }

  if (colon == NULL) {   // no sender extractable; whole remainder is text
    *has_text = true;
    size_t cpy = n < text_sz - 1 ? n : text_sz - 1;
    memcpy(text, p, cpy);
    text[cpy] = 0;
    if (text_len) *text_len = n;
    return;
  }

  size_t slen = (size_t)(colon - p);
  while (slen > 0 && (p[slen - 1] == ' ' || p[slen - 1] == '\t')) slen--;   // trim trailing spaces/tabs
  size_t cpy = slen < sender_sz - 1 ? slen : sender_sz - 1;
  memcpy(sender, p, cpy);
  sender[cpy] = 0;
  *has_sender = true;

  const uint8_t* tp = colon + 1;
  size_t tlen = n - (size_t)(tp - p);
  while (tlen > 0 && (*tp == ' ' || *tp == '\t' || *tp == '\r' || *tp == '\n')) { tp++; tlen--; }
  *has_text = true;
  cpy = tlen < text_sz - 1 ? tlen : text_sz - 1;
  memcpy(text, tp, cpy);
  text[cpy] = 0;
  if (text_len) *text_len = tlen;
}

bool allDigits(const char* tok) {
  if (tok == NULL || tok[0] == 0) return false;
  for (const char* q = tok; *q; q++) {
    if (*q < '0' || *q > '9') return false;
  }
  return true;
}

bool parseIntRange(const char* tok, long lo, long hi, long* out) {
  if (tok == NULL || tok[0] == 0) return false;
  errno = 0;
  char* end;
  long v = strtol(tok, &end, 10);
  if (end == tok || *end != 0 || errno == ERANGE || v < lo || v > hi) return false;
  *out = v;
  return true;
}

CliVerb cliVerbId(const char* tok) {
  if (tok == NULL) return CLI_VERB_NONE;
  static const struct {
    const char* name;
    CliVerb verb;
  } kVerbs[] = {
      {"status", CLI_VERB_STATUS},
      {"on", CLI_VERB_ON},
      {"off", CLI_VERB_OFF},
      {"clear", CLI_VERB_CLEAR},
      {"reset", CLI_VERB_RESET},
      {"add", CLI_VERB_ADD},
      {"del", CLI_VERB_DEL},
      {"list", CLI_VERB_LIST},
      {"set", CLI_VERB_SET},
      {"get", CLI_VERB_GET},
  };
  for (size_t i = 0; i < sizeof(kVerbs) / sizeof(kVerbs[0]); i++) {
    if (strcmp(tok, kVerbs[i].name) == 0) return kVerbs[i].verb;
  }
  return CLI_VERB_NONE;
}

bool cliOnOff(const char* tok, bool& on) {
  CliVerb v = cliVerbId(tok);
  if (v == CLI_VERB_ON) { on = true; return true; }
  if (v == CLI_VERB_OFF) { on = false; return true; }
  return false;
}
