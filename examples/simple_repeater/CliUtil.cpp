// CliUtil.cpp: the out-of-line part of the shared fork CLI helpers. Keeping
// preparation and the shared error replies in one compiled copy avoids
// duplicating them in every command handler's object.

#include "CliUtil.h"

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
