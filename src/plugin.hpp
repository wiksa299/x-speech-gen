#pragma once

#include "xspeech_speak.h"

#include <XPLMPlugin.h>
#include <cstring>
#include <cstdint>
#include <string>

inline XSpeakString view(const std::string& value) { return {value.data(), std::uint32_t(value.size())}; }
inline XSpeakRequest make_request(unsigned operation) {
    XSpeakRequest request{};
    request.version = XSPEAK_ABI_VERSION;
    request.struct_size = sizeof(request);
    request.operation = operation;
    request.status = XSPEAK_UNAVAILABLE;
    return request;
}
inline const char* status_key(unsigned status) {
    switch (status) {
    case XSPEAK_OK: return "status.ready";
    case XSPEAK_BUSY: return "status.busy";
    case XSPEAK_CANCELLED: return "status.cancelled";
    case XSPEAK_ENGINE_ERROR: return "status.engine_error";
    case XSPEAK_ENGINE_LOST: return "status.engine_lost";
    case XSPEAK_BAD_REQUEST: return "status.invalid";
    case XSPEAK_TIMEOUT: return "status.timeout";
    case XSPEAK_MODEL_UNAVAILABLE: return "status.model";
    case XSPEAK_INCOMPATIBLE: return "status.incompatible";
    case XSPEAK_NOT_FOUND: return "status.ended";
    case XSPEAK_BAD_ABI: return "status.bad_abi";
    case XSPEAK_OUTPUT_LIMIT: return "status.output_limit";
    default: return "status.unavailable";
    }
}
inline void metadata(char* name, char* signature, char* description, const char* label,
                     const char* id, const char* detail) {
    std::strcpy(name, label);
    std::strcpy(signature, id);
    std::strcpy(description, detail);
}
