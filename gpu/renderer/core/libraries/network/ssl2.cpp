// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/ssl2.h"
#include "core/libraries/network/ssl2_error.h"

namespace Libraries::Ssl2 {

int PS4_SYSV_ABI sceSslFreeCaCerts(s32 ssl_ctx_id, OrbisSslCaCerts* certs) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called");
    if (certs == nullptr) {
        return ORBIS_SSL_ERROR_INVALID_ARGUMENT;
    }
    if (certs->certs != nullptr) {
        for (s32 data = 0; data < certs->num; data++) {
            free(certs->certs[data].ptr);
        }
        delete (certs->certs);
    }

    // delete (certs->pool);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetCaCerts(s32 ssl_ctx_id, OrbisSslCaCerts* certs) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called");
    if (certs == nullptr) {
        return ORBIS_SSL_ERROR_INVALID_ARGUMENT;
    }
    // Allocate a buffer to store dummy data in.
    const char* dummy_data = "dummy";
    u64 dummy_length = strlen(dummy_data) + 1;
    char* data = static_cast<char*>(malloc(dummy_length));
    strncpy(data, dummy_data, dummy_length);
    certs->certs = new OrbisSslData{data, dummy_length};
    certs->num = 1;
    certs->pool = nullptr;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslGetMemoryPoolStats() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSslInit(std::size_t poolSize) {
    LOG_ERROR(Lib_Ssl2, "(DUMMY) called poolSize = {}", poolSize);
    // return a value >1
    static int id = 0;
    return ++id;
}

int PS4_SYSV_ABI sceSslTerm() {
    LOG_ERROR(Lib_Ssl2, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("-PoIzr3PEk0", "libSceSsl", 1, "libSceSsl", sceSslGetMemoryPoolStats);
    LIB_FUNCTION("hdpVEUDFW3s", "libSceSsl", 1, "libSceSsl", sceSslInit);
    LIB_FUNCTION("0K1yQ6Lv-Yc", "libSceSsl", 1, "libSceSsl", sceSslTerm);
};

} // namespace Libraries::Ssl2