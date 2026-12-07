#ifndef VIBEPOLLO_SESSION_PROTOCOL_H
#define VIBEPOLLO_SESSION_PROTOCOL_H

#include <stdint.h>
#include <string.h>

#define VIBEPOLLO_SESSION_BROKER_SOCKET "/run/vibepollo/session-broker.sock"
#define VIBEPOLLO_SESSION_PROTOCOL_MAGIC UINT32_C(0x56534252)
#define VIBEPOLLO_SESSION_PROTOCOL_VERSION UINT16_C(1)
/* Complete activation/restore transactions need up to seven properties for
 * each output in the bounded 64-output topology, plus the operation verb.
 * The independent message byte limit still applies to every request. */
#define VIBEPOLLO_SESSION_PROTOCOL_MAX_DISPLAY_PROPERTIES (UINT32_C(64) * UINT32_C(7))
#define VIBEPOLLO_SESSION_PROTOCOL_MAX_ARGUMENTS (VIBEPOLLO_SESSION_PROTOCOL_MAX_DISPLAY_PROPERTIES + UINT32_C(1))
#define VIBEPOLLO_SESSION_PROTOCOL_MAX_MESSAGE UINT32_C(131072)
#define VIBEPOLLO_SESSION_PROTOCOL_OUTPUT_CHUNK UINT32_C(16384)
/* No terminal broker acknowledgement was received; mutation completion is unknown. */
#define VIBEPOLLO_SESSION_COMPLETION_UNKNOWN 125
/* KScreen requests are cancelled and reaped by the broker before reporting exit. */
#define VIBEPOLLO_SESSION_DISPLAY_TIMEOUT_MS UINT64_C(5000)
/* Frametop's KWin window moves ("kwin-windows move"): at most this many words
 * to a request, each at most this long (src/platform/linux/frametop_kwin_windows.h). */
#define VIBEPOLLO_SESSION_KWIN_WINDOWS_MAX_MOVES 32
#define VIBEPOLLO_SESSION_KWIN_WINDOWS_MAX_WORD 256

enum vibepollo_session_message_type {
  VIBEPOLLO_SESSION_REQUEST = 1,
  VIBEPOLLO_SESSION_STDOUT = 2,
  VIBEPOLLO_SESSION_STDERR = 3,
  VIBEPOLLO_SESSION_EXIT = 4,
};

/*
 * This protocol is local to one machine and intentionally uses native byte
 * order. Fixed-width fields and an exact version still make every message
 * self-describing and reject ABI or implementation drift instead of silently
 * reinterpreting it.
 */
struct vibepollo_session_message {
  uint32_t magic;
  uint16_t version;
  uint16_t type;
  uint32_t payload_length;
  uint32_t argument_count;
  uint64_t generation;
  int32_t status;
  uint32_t reserved;
};

/*
 * The requests that carry a descriptor: session-exec passes its stdin (the read
 * end of the host's pipe) with SCM_RIGHTS, and the broker gives it to the worker
 * as stdin. Every other request carries none, and is rejected with one.
 * audio-mic-source: a Frametop client's microphone. clipboard: the desktop's
 * clipboard (vibepollo-clipboard), its requests on that pipe.
 */
#define VIBEPOLLO_SESSION_INPUT_OPERATION "audio-mic-source"
#define VIBEPOLLO_SESSION_CLIPBOARD_OPERATION "clipboard"

static inline int vibepollo_session_takes_input(const char *operation) {
  return operation && (!strcmp(operation, VIBEPOLLO_SESSION_INPUT_OPERATION) ||
                       !strcmp(operation, VIBEPOLLO_SESSION_CLIPBOARD_OPERATION));
}

#ifdef __cplusplus
static_assert(sizeof(struct vibepollo_session_message) == 32,
#else
_Static_assert(sizeof(struct vibepollo_session_message) == 32,
#endif
               "session broker protocol header must remain fixed-size");

#endif
