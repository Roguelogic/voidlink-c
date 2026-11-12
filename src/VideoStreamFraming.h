#pragma once

#include "Limelight.h"

typedef struct _VIDEO_STREAM_FRAMING {
    uint8_t header[2];
    int headerBytes;
    int payloadLength;
    int payloadBytes;
} VIDEO_STREAM_FRAMING;

// Read at most one piece of the header and one piece of the payload per call.
// Keep the same output buffer until a complete packet or a fatal error.
static inline int readFramedVideoPacket(VIDEO_STREAM_FRAMING* framing, const LI_VIDEO_TRANSPORT* transport,
                                       void* buffer, int minimumLength, int capacity, int timeoutMs) {
    if (framing->payloadLength == 0) {
        int remaining = (int)sizeof(framing->header) - framing->headerBytes;
        int bytes = transport->read(transport->context, framing->header + framing->headerBytes,
                                    remaining, timeoutMs);
        if (bytes < 0) {
            return ML_ERROR_VIDEO_TRANSPORT_DISCONNECTED;
        }
        if (bytes > remaining) {
            return ML_ERROR_VIDEO_TRANSPORT_PROTOCOL;
        }
        framing->headerBytes += bytes;
        if (framing->headerBytes != (int)sizeof(framing->header)) {
            return 0;
        }

        framing->payloadLength = (framing->header[0] << 8) | framing->header[1];
        if (framing->payloadLength < minimumLength || framing->payloadLength > capacity) {
            return ML_ERROR_VIDEO_TRANSPORT_PROTOCOL;
        }
    }

    int remaining = framing->payloadLength - framing->payloadBytes;
    int bytes = transport->read(transport->context, (char*)buffer + framing->payloadBytes,
                                remaining, timeoutMs);
    if (bytes < 0) {
        return ML_ERROR_VIDEO_TRANSPORT_DISCONNECTED;
    }
    if (bytes > remaining) {
        return ML_ERROR_VIDEO_TRANSPORT_PROTOCOL;
    }
    framing->payloadBytes += bytes;
    if (framing->payloadBytes != framing->payloadLength) {
        return 0;
    }

    int length = framing->payloadLength;
    framing->headerBytes = 0;
    framing->payloadLength = 0;
    framing->payloadBytes = 0;
    return length;
}
