#include "VideoStreamFraming.h"

#include <assert.h>
#include <string.h>

typedef struct _READ_STEP {
    int count;
    uint8_t data[4];
} READ_STEP;

typedef struct _TEST_STREAM {
    const READ_STEP* steps;
    int nextStep;
    int stepCount;
} TEST_STREAM;

static int testRead(void* context, void* buffer, int capacity, int timeoutMs) {
    TEST_STREAM* stream = context;
    assert(stream->nextStep < stream->stepCount);
    assert(timeoutMs == 100);
    const READ_STEP* step = &stream->steps[stream->nextStep++];
    if (step->count > 0 && step->count <= capacity) {
        memcpy(buffer, step->data, step->count);
    }
    return step->count;
}

static void testFragmentedPackets(void) {
    const READ_STEP steps[] = {
        { 1, { 0 } }, { 0, { 0 } }, { 1, { 4 } }, { 1, { 1 } },
        { 0, { 0 } }, { 3, { 2, 3, 4 } }, { 2, { 0, 3 } }, { 3, { 5, 6, 7 } },
    };
    TEST_STREAM stream = { steps, 0, sizeof(steps) / sizeof(*steps) };
    LI_VIDEO_TRANSPORT transport = { testRead, &stream };
    VIDEO_STREAM_FRAMING framing = { 0 };
    uint8_t buffer[4];

    for (int i = 0; i < 4; i++) {
        assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) == 0);
    }
    assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) == 4);
    assert(memcmp(buffer, (uint8_t[]) { 1, 2, 3, 4 }, 4) == 0);
    assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) == 3);
    assert(memcmp(buffer, (uint8_t[]) { 5, 6, 7 }, 3) == 0);
    assert(stream.nextStep == stream.stepCount);
}

static void testBadLengths(void) {
    const READ_STEP invalidHeaders[] = {
        { 2, { 0, 0 } }, { 2, { 0, 1 } }, { 2, { 0, 5 } }, { 2, { 1, 0 } }, { 3, { 0, 0, 0 } },
    };

    for (unsigned i = 0; i < sizeof(invalidHeaders) / sizeof(*invalidHeaders); i++) {
        TEST_STREAM stream = { &invalidHeaders[i], 0, 1 };
        LI_VIDEO_TRANSPORT transport = { testRead, &stream };
        VIDEO_STREAM_FRAMING framing = { 0 };
        uint8_t buffer[4];
        assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) ==
               ML_ERROR_VIDEO_TRANSPORT_PROTOCOL);
        assert(stream.nextStep == 1);
    }
}

static void testDisconnectDuringPacket(void) {
    const READ_STEP steps[] = { { 2, { 0, 4 } }, { 1, { 42 } }, { -1, { 0 } } };
    TEST_STREAM stream = { steps, 0, sizeof(steps) / sizeof(*steps) };
    LI_VIDEO_TRANSPORT transport = { testRead, &stream };
    VIDEO_STREAM_FRAMING framing = { 0 };
    uint8_t buffer[4];

    assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) == 0);
    assert(readFramedVideoPacket(&framing, &transport, buffer, 2, sizeof(buffer), 100) ==
           ML_ERROR_VIDEO_TRANSPORT_DISCONNECTED);
}

int main(void) {
    testFragmentedPackets();
    testBadLengths();
    testDisconnectDuringPacket();
    return 0;
}
