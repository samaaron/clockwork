// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-Clockwork-Commercial
// Copyright (c) 2026 Sam Aaron
//
// clockwork_client_status_text() (clockwork_client.h). It is in a separate file so that a sandboxed build, which
// implements the client API in src/sandbox, can compile it without the rest of clockwork_client.cpp.
#include "clockwork_client.h"

const char* clockwork_client_status_text(ClockworkStatus s) {
    switch (s) {
        case CLOCKWORK_OK:           return "ok";
        case CLOCKWORK_E_ARG:        return "invalid argument";
        case CLOCKWORK_E_VERSION:    return "engine layout is a version this build does not read";
        case CLOCKWORK_E_NOT_FOUND:  return "no engine there";
        case CLOCKWORK_E_PERM:       return "engine found but not permitted";
        case CLOCKWORK_E_ABSENT:     return "this engine has no such region";
        case CLOCKWORK_E_FULL:       return "ingress ring full; retry";
        case CLOCKWORK_E_TOO_BIG:    return "message larger than the ring can hold";
        case CLOCKWORK_E_CLOSED:     return "engine closed";
        case CLOCKWORK_E_NOMEM:      return "out of memory";
        case CLOCKWORK_E_NO_INSTANCE: return "no instance: the engine is between guests; wait for setup";
        case CLOCKWORK_E_BUSY:       return "another peer holds the command plane";
        case CLOCKWORK_E_TIMEOUT:    return "the wait's time passed with nothing new";
    }
    return "unknown status";
}
