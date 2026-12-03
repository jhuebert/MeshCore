// QaLog.cpp - opt-in, bounded diagnostics log. Built only with WITH_QA_LOG.
// Fork-owned; no debug logging from a specific troubleshooting session lives
// here, just a generic tag and message store with a bounded CLI reader.

#ifdef WITH_QA_LOG

#include "QaLog.h"

#include "QaLogConfig.h"
#include "PersistUtil.h"
#include "CliUtil.h"

#if defined(ESP_PLATFORM)
#include <esp_system.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

FILESYSTEM* qa_fs = NULL;
uint32_t qa_boots = 0;
size_t qa_bytes = 0;   // cached file size: one open per line, not two

void qaAppend(const char* line, size_t len) {
  if (qa_fs == NULL || len == 0) return;
  if (qa_bytes + len > QA_LOG_MAX_BYTES) {
    qa_fs->remove(QA_LOG_FILE);   // reset at the cap: no unbounded flash use
    qa_bytes = 0;
  }
  File f = fsOpenAppend(qa_fs, QA_LOG_FILE);
  if (!f) return;
  if (f.write((const uint8_t*)line, len) == len) qa_bytes += len;
  f.close();
}

}   // namespace

void qaLogInit(void* fs, const char* firmware_version) {
  qa_fs = static_cast<FILESYSTEM*>(fs);
  qa_boots++;
  qa_bytes = 0;
  if (qa_fs != NULL) {
    File f = fsOpenRead(qa_fs, QA_LOG_FILE);
    if (f) {
      qa_bytes = f.size();
      f.close();
    }
  }
#if defined(ESP_PLATFORM)
  qaLog("BOOT", "ver=%s boot=%u reset=%d", firmware_version != NULL ? firmware_version : "?",
        (unsigned)qa_boots, (int)esp_reset_reason());
#else
  qaLog("BOOT", "ver=%s boot=%u", firmware_version != NULL ? firmware_version : "?",
        (unsigned)qa_boots);
#endif
}

void qaLog(const char* tag, const char* fmt, ...) {
  if (qa_fs == NULL) return;
  // One line buffer for the whole record: the CLI path runs on a small stack.
  char line[QA_LOG_LINE_MAX];
  int n = snprintf(line, sizeof(line), "t=%lu tag=%s ", (unsigned long)millis(),
                   tag != NULL ? tag : "?");
  if (n < 0 || (size_t)n >= sizeof(line) - 2) return;
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
  va_end(ap);
  size_t len = strlen(line);
  line[len++] = '\n';
  qaAppend(line, len);
}

void qaLogCli(const char* tag, const char* command) {
  char buf[32];
  if (!cliCopyCommand(buf, sizeof(buf), command)) return;
  char* p = buf;
  char* verb = nextToken(&p);
  if (verb == NULL) return;
  qaLog("CLI", "tag=%s verb=%s", tag, verb);
}

void qaLogPersist(const char* tag, const char* op, bool ok) {
  qaLog("PERSIST", "tag=%s op=%s ok=%d", tag, op, ok ? 1 : 0);
}

void qaLogState(const char* tag, const char* what, const char* value) {
  qaLog("STATE", "tag=%s %s=%s", tag, what, value);
}

// Keep the dispatcher frame tiny: handleCommand() calls this for every CLI
// command, and the log branch needs a read chunk plus a skip buffer. Those
// live in the noinline helper so a non-qa command pays almost no stack.
#if defined(__GNUC__)
#define QA_NOINLINE __attribute__((noinline))
#else
#define QA_NOINLINE
#endif

namespace {

QA_NOINLINE bool qaLogRead(char* p, char* reply) {
  unsigned long ofs = 0;
  char* arg = nextToken(&p);
  if (arg != NULL) {
    char* end = NULL;
    ofs = strtoul(arg, &end, 10);
    if (end == arg || *end != 0) {
      snprintf(reply, CLI_REPLY_MAX, "Err - qa log offset must be a number");
      return true;
    }
  }
  if (!cliNoExtra(p, reply, "Err - qa log [<ofs>]")) return true;
  if (qa_fs == NULL) {
    snprintf(reply, CLI_REPLY_MAX, "qa log empty");
    return true;
  }
  File f = fsOpenRead(qa_fs, QA_LOG_FILE);
  if (!f) {
    snprintf(reply, CLI_REPLY_MAX, "qa log empty");
    return true;
  }
  size_t tot = f.size();
  if (ofs > tot) ofs = 0;
  // Skip by reading: some platform File handles ignore seek() in read mode,
  // and a silent no-op there would hand back the head of the file forever.
  char skip[32];
  for (size_t left = ofs; left > 0; ) {
    size_t want = left < sizeof(skip) ? left : sizeof(skip);
    size_t got = f.read((uint8_t*)skip, want);
    if (got == 0) break;
    left -= got;
  }
  char chunk[QA_LOG_READ_CHUNK];
  size_t rd = f.read((uint8_t*)chunk, sizeof(chunk) - 1);
  chunk[rd] = 0;
  for (size_t i = 0; i < rd; i++) {
    if (chunk[i] == '\n') chunk[i] = ';';
    else if ((unsigned char)chunk[i] < 32) chunk[i] = '.';
  }
  f.close();
  int n = snprintf(reply, CLI_REPLY_MAX, "ofs=%lu tot=%lu %s", ofs,
                   (unsigned long)tot, chunk);
  unsigned long next = ofs + rd;
  if (next < tot && n > 0 && (size_t)n + 24 < CLI_REPLY_MAX) {
    snprintf(reply + n, CLI_REPLY_MAX - (size_t)n, " next=%lu", next);
  }
  return true;
}

QA_NOINLINE bool qaCommand(const char* command, char* reply) {
  char scratch[24];
  if (!cliCopyCommand(scratch, sizeof(scratch), command)) {
    snprintf(reply, CLI_REPLY_MAX, "Err - qa command too long");
    return true;
  }
  char* p = scratch;
  nextToken(&p);   // the "qa" verb
  char* sub = nextToken(&p);

  if (sub != NULL && strcmp(sub, "clear") == 0) {
    if (!cliNoExtra(p, reply, "Err - qa clear")) return true;
    bool ok = qa_fs != NULL && qa_fs->remove(QA_LOG_FILE);
    if (ok) qa_bytes = 0;
    snprintf(reply, CLI_REPLY_MAX, "qa cleared %d", ok ? 1 : 0);
    return true;
  }

  if (sub != NULL && strcmp(sub, "status") == 0) {
    if (!cliNoExtra(p, reply, "Err - qa status")) return true;
    snprintf(reply, CLI_REPLY_MAX, "qa on; bytes=%u cap=%u boots=%u",
             (unsigned)qa_bytes, (unsigned)QA_LOG_MAX_BYTES, (unsigned)qa_boots);
    return true;
  }

  if (sub != NULL && strcmp(sub, "log") == 0) return qaLogRead(p, reply);

  snprintf(reply, CLI_REPLY_MAX, "Err - qa log [<ofs>] | qa clear | qa status");
  return true;
}

}   // namespace

bool qaCli(const char* command, char* reply) {
  if (command == NULL || reply == NULL) return false;
  if (!cliStartsWith(command, "qa ")) return false;
  return qaCommand(command, reply);
}

#endif   // WITH_QA_LOG
