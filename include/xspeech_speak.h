#ifndef XSPEECH_SPEAK_H
#define XSPEECH_SPEAK_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XSPEAK_PROVIDER_SIGNATURE "wiksa.x-speech-speak"
#define XSPEAK_ABI_VERSION 1u
#define XSPEAK_MESSAGE_REQUEST 0x58535011
#define XSPEAK_MESSAGE_EVENT 0x58535012
#define XSPEAK_SAMPLE_RATE 24000u
#define XSPEAK_MAX_TEXT_BYTES 8192u
#define XSPEAK_MAX_RULES 64u

enum XSpeakOperation { XSPEAK_GET_STATUS = 1, XSPEAK_GET_CAPABILITIES, XSPEAK_SPEAK, XSPEAK_CANCEL };
enum XSpeakStatus {
    XSPEAK_OK, XSPEAK_UNAVAILABLE, XSPEAK_BAD_ABI, XSPEAK_BAD_REQUEST, XSPEAK_BUSY,
    XSPEAK_CANCELLED, XSPEAK_ENGINE_LOST, XSPEAK_ENGINE_ERROR, XSPEAK_NOT_FOUND, XSPEAK_TIMEOUT,
    XSPEAK_MODEL_UNAVAILABLE, XSPEAK_INCOMPATIBLE, XSPEAK_OUTPUT_LIMIT
};
enum XSpeakDelivery { XSPEAK_COMPLETE = 0, XSPEAK_STREAM = 1 };
enum XSpeakRadioProfile { XSPEAK_DEFAULT_RADIO_PROFILE = 0, XSPEAK_SERA, XSPEAK_FAA };
enum XSpeakEventKind { XSPEAK_AUDIO = 1, XSPEAK_DONE };
enum XSpeakOption {
    XSPEAK_TEMPERATURE = 1u << 0, XSPEAK_SEED = 1u << 1, XSPEAK_GUIDANCE = 1u << 2,
    XSPEAK_DURATION_DELTA = 1u << 3, XSPEAK_MAX_TOKENS = 1u << 4, XSPEAK_GAIN_DB = 1u << 5
};
enum XSpeakValueKind {
    XSPEAK_RUNWAY = 1, XSPEAK_HEADING, XSPEAK_FLIGHT_LEVEL, XSPEAK_ALTITUDE, XSPEAK_SPEED,
    XSPEAK_WIND, XSPEAK_FREQUENCY, XSPEAK_QNH, XSPEAK_SQUAWK, XSPEAK_REGISTRATION, XSPEAK_CALL_SIGN,
    XSPEAK_NUMBER, XSPEAK_DIGITS, XSPEAK_DECIMAL, XSPEAK_ICAO, XSPEAK_VISIBILITY, XSPEAK_RVR,
    XSPEAK_CLOUD_HEIGHT, XSPEAK_CLOCK, XSPEAK_TIME, XSPEAK_RADIO_NUMBER, XSPEAK_SPELL
};

typedef struct XSpeakString {
    const char *data;
    uint32_t bytes;
} XSpeakString;

typedef struct XSpeakRule {
    XSpeakString expression;
    XSpeakString spoken;
    XSpeakString language;
    uint32_t case_sensitive;
} XSpeakRule;

typedef struct XSpeakAnnotation {
    uint32_t start; /* Inclusive UTF-8 byte offset in request.text. */
    uint32_t end;   /* Exclusive UTF-8 byte offset. */
    uint32_t kind;
} XSpeakAnnotation;

/* Send synchronously from an XPLM callback. Zero-initialize, then set version,
 * struct_size, operation and status = XSPEAK_UNAVAILABLE. Borrowed input data is
 * copied before an accepted SPEAK returns. CANCEL uses the returned request_id.
 * After CANCEL returns XSPEAK_OK, no further AUDIO is dispatched for that request.
 * GET_CAPABILITIES writes UTF-8 JSON including NUL to the caller's buffer; on
 * XSPEAK_OUTPUT_LIMIT, result_bytes is the required size. GET_STATUS reports
 * ready and busy even when the engine is still starting. The four leading
 * uint32_t fields form a stable header. A mismatched version or a request
 * shorter than XSpeakRequest receives XSPEAK_BAD_ABI if status fits in the header. */
typedef struct XSpeakRequest {
    uint32_t version, struct_size, operation, status;
    uint64_t request_id;
    XSpeakString text, model, language, voice;
    uint32_t delivery;
    uint32_t options;
    float temperature, guidance, duration_delta, gain_db;
    uint64_t seed;
    uint32_t max_tokens_per_chunk, rule_count, annotation_count;
    const XSpeakRule *rules;
    const XSpeakAnnotation *annotations;
    char *result;
    uint32_t result_capacity, result_bytes, ready, busy;
    uint32_t radio_profile; /* XSpeakRadioProfile. Zero uses the user's setting. */
} XSpeakRequest;

/* Receive on X-Plane's main thread. AUDIO buffers are mono float32 at
 * XSPEAK_SAMPLE_RATE and remain valid only during the callback. Offset counts
 * samples from the start. DONE is terminal, even if no AUDIO was received.
 * An error may terminate a stream after partial audio. XSPEAK_OUTPUT_LIMIT in
 * DONE indicates that this request reached a provider audio delivery limit. */
typedef struct XSpeakEvent {
    uint32_t version, struct_size, kind, status;
    uint64_t request_id, offset;
    const float *samples;
    uint32_t sample_count;
    const char *detail;
} XSpeakEvent;

#ifdef __cplusplus
}
#endif
#endif
