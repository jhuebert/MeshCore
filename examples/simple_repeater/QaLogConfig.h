// QaLogConfig.h - constants for the opt-in diagnostics log.
// Fork-owned; the values matter only in a WITH_QA_LOG build.

#ifndef _QA_LOG_CONFIG_H
#define _QA_LOG_CONFIG_H

#define QA_LOG_FILE             "/qa_log"
#define QA_LOG_MAX_BYTES        (24U * 1024U)
#define QA_LOG_LINE_MAX         160U
#define QA_LOG_READ_CHUNK       100U

#endif   // _QA_LOG_CONFIG_H
