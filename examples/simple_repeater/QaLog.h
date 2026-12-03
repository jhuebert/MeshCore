// QaLog.h - opt-in, bounded diagnostics log for the fork.
//
// Compiled only when WITH_QA_LOG is defined. Otherwise every entry point is a
// real empty inline function, not a macro: a temporary call still evaluates
// its arguments, and the optimizer removes it entirely in a normal build.
// No file, CLI or log code is present unless the flag is set.

#ifndef _QA_LOG_H
#define _QA_LOG_H

#ifdef WITH_QA_LOG
#include <Arduino.h>   // FILESYSTEM, File, millis()
#include <stdbool.h>

void qaLogInit(void* fs, const char* firmware_version);
void qaLog(const char* tag, const char* fmt, ...);
void qaLogCli(const char* tag, const char* command);
void qaLogPersist(const char* tag, const char* op, bool ok);
void qaLogState(const char* tag, const char* what, const char* value);
bool qaCli(const char* command, char* reply);

#else

inline void qaLogInit(void* fs, const char* firmware_version) {
  (void)fs; (void)firmware_version;
}
inline void qaLog(const char* tag, const char* fmt, ...) {
  (void)tag; (void)fmt;
}
inline void qaLogCli(const char* tag, const char* command) {
  (void)tag; (void)command;
}
inline void qaLogPersist(const char* tag, const char* op, bool ok) {
  (void)tag; (void)op; (void)ok;
}
inline void qaLogState(const char* tag, const char* what, const char* value) {
  (void)tag; (void)what; (void)value;
}
inline bool qaCli(const char* command, char* reply) {
  (void)command; (void)reply;
  return false;
}

#endif

#endif   // _QA_LOG_H
