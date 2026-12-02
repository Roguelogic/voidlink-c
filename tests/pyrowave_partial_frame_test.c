#include "../src/Limelight-internal.h"
#include "../src/rswrapper.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Globals required by RtpVideoQueue.c and VideoDepacketizer.c
STREAM_CONFIGURATION StreamConfig;
CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
DECODER_RENDERER_CALLBACKS VideoCallbacks;
int NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE;
int AppVersionQuad[4] = { 7, 1, 450, -1 };
bool ReferenceFrameInvalidationSupported = false;

static uint64_t g_testNowUs = 1000000ULL;
static int g_idrRequests = 0;
static int g_fecStatusReports = 0;
static uint32_t g_lastFecFrame = 0;
static uint8_t g_lastFecBlock = 0;
static uint16_t g_lastFecReceivedData = 0;
static uint16_t g_lastFecTotalData = 0;

uint64_t PltGetMicroseconds(void) {
    return g_testNowUs;
}

int PltCreateMutex(PLT_MUTEX* mutex) {
    memset(mutex, 0, sizeof(*mutex));
    return 0;
}
void PltDeleteMutex(PLT_MUTEX* mutex) { (void)mutex; }
void PltLockMutex(PLT_MUTEX* mutex) { (void)mutex; }
void PltUnlockMutex(PLT_MUTEX* mutex) { (void)mutex; }
int PltCreateConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) {
    (void)mutex;
    memset(cond, 0, sizeof(*cond));
    return 0;
}
void PltDeleteConditionVariable(PLT_COND* cond) { (void)cond; }
void PltSignalConditionVariable(PLT_COND* cond) { (void)cond; }
void PltWaitForConditionVariable(PLT_COND* cond, PLT_MUTEX* mutex) { (void)cond; (void)mutex; }

bool isReferenceFrameInvalidationSupportedByDecoder(void) { return false; }
bool isReferenceFrameInvalidationEnabled(void) { return false; }
void connectionSawFrame(uint32_t frameIndex) { (void)frameIndex; }
void connectionReceivedCompleteFrame(uint32_t frameIndex, bool frameIsLTR) {
    (void)frameIndex;
    (void)frameIsLTR;
}
void connectionDetectedFrameLoss(uint32_t startFrame, uint32_t endFrame) {
    (void)startFrame;
    (void)endFrame;
}
void notifyKeyFrameReceived(void) {}
void LiRequestIdrFrame(void) { g_idrRequests++; }
bool LiGetCurrentHostDisplayHdrMode(void) { return false; }
bool LiGetEstimatedRttInfo(uint32_t* estimatedRtt, uint32_t* estimatedRttVariance) {
    (void)estimatedRtt;
    (void)estimatedRttVariance;
    return false;
}
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS fecStatus) {
    g_fecStatusReports++;
    g_lastFecFrame = ntohl(fecStatus->frameIndex);
    g_lastFecBlock = fecStatus->multiFecBlockIndex;
    g_lastFecReceivedData = ntohs(fecStatus->receivedDataPackets);
    g_lastFecTotalData = ntohs(fecStatus->totalDataPackets);
}

#define MAX_CAPTURED_UNITS 8
typedef struct _CAPTURED_BUFFER {
    int bufferType;
    int length;
    uint8_t firstBytes[8];
} CAPTURED_BUFFER;

typedef struct _CAPTURED_UNIT {
    int frameNumber;
    int frameType;
    int fullLength;
    uint16_t criticalPackets;
    int bufferCount;
    CAPTURED_BUFFER buffers[64];
} CAPTURED_UNIT;

static CAPTURED_UNIT g_units[MAX_CAPTURED_UNITS];
static int g_unitCount = 0;

static int testSubmitDecodeUnit(PDECODE_UNIT decodeUnit) {
    assert(g_unitCount < MAX_CAPTURED_UNITS);
    CAPTURED_UNIT* u = &g_units[g_unitCount++];
    memset(u, 0, sizeof(*u));
    u->frameNumber = decodeUnit->frameNumber;
    u->frameType = decodeUnit->frameType;
    u->fullLength = decodeUnit->fullLength;
    u->criticalPackets = decodeUnit->pyrowaveCriticalPackets;
    for (PLENTRY e = decodeUnit->bufferList; e != NULL; e = e->next) {
        assert(u->bufferCount < (int)(sizeof(u->buffers) / sizeof(u->buffers[0])));
        CAPTURED_BUFFER* cb = &u->buffers[u->bufferCount++];
        cb->bufferType = e->bufferType;
        cb->length = e->length;
        if (e->data != NULL && e->length > 0) {
            int n = e->length < 8 ? e->length : 8;
            memcpy(cb->firstBytes, e->data, (size_t)n);
        }
    }
    return DR_OK;
}

static void resetCapturedUnits(void) {
    memset(g_units, 0, sizeof(g_units));
    g_unitCount = 0;
    g_idrRequests = 0;
    g_fecStatusReports = 0;
}

static int queueSyntheticPacket(
    PRTP_VIDEO_QUEUE queue,
    uint32_t frameNumber,
    uint16_t seqNum,
    uint32_t spi,
    uint8_t blockIndex,
    uint8_t lastBlockNumber,
    uint32_t dataShards,
    uint32_t fecIndex,
    uint8_t fecPercent,
    uint8_t extraFlags,
    uint16_t criticalPackets,
    uint16_t lastPayloadLen,
    uint8_t fillByte,
    bool isParity
) {
    int rtpHeaderBytes = FIXED_RTP_HEADER_SIZE + 4; // FLAG_EXTENSION
    int payloadBytes = StreamConfig.packetSize - (int)sizeof(NV_VIDEO_PACKET);
    int totalPacketLen = rtpHeaderBytes + StreamConfig.packetSize;
    int bufLen = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE + (int)sizeof(RTPV_QUEUE_ENTRY);

    char* mem = (char*)calloc(1, (size_t)bufLen);
    assert(mem != NULL);

    PRTP_PACKET rtp = (PRTP_PACKET)mem;
    rtp->header = 0x80 | FLAG_EXTENSION;
    rtp->sequenceNumber = seqNum; // Host byte order, as VideoStream passes after swapping
    rtp->timestamp = frameNumber * 750;
    rtp->ssrc = 0x12345678;

    PNV_VIDEO_PACKET nv = (PNV_VIDEO_PACKET)(mem + rtpHeaderBytes);
    nv->streamPacketIndex = LE32(spi << 8);
    nv->frameIndex = LE32(frameNumber);
    nv->flags = FLAG_CONTAINS_PIC_DATA;
    if (fecIndex == 0) {
        nv->flags |= FLAG_SOF;
    }
    if (!isParity && fecIndex == dataShards - 1) {
        nv->flags |= FLAG_EOF;
    }
    nv->extraFlags = extraFlags;
    nv->multiFecFlags = 0x10;
    nv->multiFecBlocks = (uint8_t)(((lastBlockNumber & 0x3) << 6) | ((blockIndex & 0x3) << 4));
    nv->fecInfo = LE32(((dataShards & 0x3FFu) << 22) | ((fecIndex & 0x3FFu) << 12) | ((fecPercent & 0xFFu) << 4));

    uint8_t* payload = (uint8_t*)(nv + 1);
    memset(payload, fillByte, (size_t)payloadBytes);

    if (blockIndex == 0 && fecIndex == 0) {
        // 8-byte short frame header
        payload[0] = 0x01;
        payload[1] = 10;
        payload[2] = 0;
        payload[3] = 2; // IDR
        payload[4] = (uint8_t)(lastPayloadLen & 0xFF);
        payload[5] = (uint8_t)(lastPayloadLen >> 8);
        payload[6] = (uint8_t)(criticalPackets & 0xFF);
        payload[7] = (uint8_t)(criticalPackets >> 8);
        // Fake extended sequence header right after 8-byte frame header
        payload[8] = 0x00;
        payload[9] = 0x00;
        payload[10] = 0x00;
        payload[11] = 0x80;
    }

    PRTPV_QUEUE_ENTRY entry = (PRTPV_QUEUE_ENTRY)(mem + StreamConfig.packetSize + MAX_RTP_HEADER_SIZE);
    int rc = RtpvAddPacket(queue, rtp, totalPacketLen, entry);
    if (rc != RTPF_RET_QUEUED) {
        free(mem);
    }
    return rc;
}

static void initHarness(PRTP_VIDEO_QUEUE queue) {
    memset(&StreamConfig, 0, sizeof(StreamConfig));
    StreamConfig.packetSize = 128;
    StreamConfig.width = 1920;
    StreamConfig.height = 1080;
    StreamConfig.fps = 120;
    StreamConfig.colorSpace = COLORSPACE_REC_709;
    StreamConfig.streamingRemotely = STREAM_CFG_LOCAL;

    memset(&VideoCallbacks, 0, sizeof(VideoCallbacks));
    VideoCallbacks.capabilities = CAPABILITY_DIRECT_SUBMIT;
    VideoCallbacks.submitDecodeUnit = testSubmitDecodeUnit;

    memset(&ListenerCallbacks, 0, sizeof(ListenerCallbacks));
    NegotiatedVideoFormat = VIDEO_FORMAT_PYROWAVE;
    g_testNowUs = 1000000ULL;
    resetCapturedUnits();

    initializeVideoDepacketizer(StreamConfig.packetSize);
    RtpvInitializeQueue(queue);
}

static void destroyHarness(PRTP_VIDEO_QUEUE queue) {
    destroyVideoDepacketizer();
    RtpvCleanupQueue(queue);
}

static void testCompleteAndPartialDetailInteriorLoss(void) {
    RTP_VIDEO_QUEUE queue;
    initHarness(&queue);

    int payloadLen = StreamConfig.packetSize - (int)sizeof(NV_VIDEO_PACKET);

    // Frame 1: Complete 2-block frame (Block 0: 3 shards, Block 1: 4 shards)
    uint16_t seq = 100;
    uint32_t spi = 100;
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t extra = (i == 0 || i == 2) ? NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START : 0;
        assert(queueSyntheticPacket(&queue, 1, seq++, spi++, 0, 1, 3, i, 0, extra, 3, (uint16_t)payloadLen, (uint8_t)(0x10 + i), false) == RTPF_RET_QUEUED);
    }
    for (uint32_t i = 0; i < 4; i++) {
        uint8_t extra = (i == 0 || i == 2) ? NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START : 0;
        assert(queueSyntheticPacket(&queue, 1, seq++, spi++, 1, 1, 4, i, 0, extra, 3, (uint16_t)payloadLen, (uint8_t)(0x20 + i), false) == RTPF_RET_QUEUED);
    }
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 1);
    assert(g_units[0].criticalPackets == 3);
    assert(g_units[0].bufferCount == 7);
    assert(g_units[0].buffers[0].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[2].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[3].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[4].bufferType == BUFFER_TYPE_PICDATA);
    assert(g_units[0].buffers[5].bufferType == BUFFER_TYPE_RECORD_START);

    // Frame 2: Critical Block 0 (3 shards + 2 parity, lose shard 1 so RS must stay clean with 2 parity),
    // Detail Block 1 (4 shards, 0% FEC): drop shard 1 (seq_b1 + 1), arrive shard 0, 2, 3 (final packet!)
    resetCapturedUnits();
    g_testNowUs += 8000;
    uint32_t block0SeqBase = seq;
    uint32_t block0SpiBase = spi;
    for (uint32_t i = 0; i < 3; i++) {
        uint8_t extra = (i == 0) ? NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START : 0;
        assert(queueSyntheticPacket(&queue, 2, (uint16_t)(block0SeqBase + i), block0SpiBase + i, 0, 1, 3, i, 50, extra, 3, (uint16_t)payloadLen, (uint8_t)(0x30 + i), false) == RTPF_RET_QUEUED);
    }
    seq = (uint16_t)(block0SeqBase + 5); // 3 data + 2 parity
    spi = block0SpiBase + 5;

    // Block 1: shard 0, skip shard 1, shard 2 (RECORD_START), shard 3 (EOF, last data packet)
    assert(queueSyntheticPacket(&queue, 2, seq, spi, 1, 1, 4, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 3, (uint16_t)payloadLen, 0x40, false) == RTPF_RET_QUEUED);
    // Drop index 1 (seq+1)
    assert(queueSyntheticPacket(&queue, 2, (uint16_t)(seq + 2), spi + 2, 1, 1, 4, 2, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 3, (uint16_t)payloadLen, 0x42, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 2, (uint16_t)(seq + 3), spi + 3, 1, 1, 4, 3, 0, 0, 3, (uint16_t)payloadLen, 0x43, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 0);
    assert(RtpvNeedsShortPoll(&queue));

    // After 1000 us silence, stall check flushes partial frame 2!
    g_testNowUs += 1000;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 2);
    assert(g_units[0].criticalPackets == 3);
    assert(g_units[0].bufferCount == 7);
    assert(g_units[0].buffers[3].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[4].bufferType == BUFFER_TYPE_LOST);
    assert(g_units[0].buffers[5].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[5].firstBytes[0] == 0x42);
    assert(g_units[0].buffers[6].bufferType == BUFFER_TYPE_PICDATA);
    assert(g_units[0].buffers[6].firstBytes[0] == 0x43);
    assert(g_fecStatusReports == 1);
    assert(g_lastFecFrame == 2);
    assert(g_lastFecBlock == 1);
    assert(g_lastFecReceivedData == 3);
    assert(g_lastFecTotalData == 4);

    destroyHarness(&queue);
}

static void testLostTailAndMissingCriticalDropRecovery(void) {
    RTP_VIDEO_QUEUE queue;
    initHarness(&queue);

    int payloadLen = StreamConfig.packetSize - (int)sizeof(NV_VIDEO_PACKET);

    // Frame 1: Block 0 complete, Block 1 missing final packet (index 2 of 3).
    // Short poll must be armed and flush after 1500 us tail silence even without Frame 2!
    for (uint32_t i = 0; i < 2; i++) {
        assert(queueSyntheticPacket(&queue, 1, (uint16_t)(10 + i), 10 + i, 0, 1, 2, i, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x50, false) == RTPF_RET_QUEUED);
    }
    assert(queueSyntheticPacket(&queue, 1, 12, 12, 1, 1, 3, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x51, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 1, 13, 13, 1, 1, 3, 1, 0, 0, 2, (uint16_t)payloadLen, 0x52, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 0);
    assert(RtpvNeedsShortPoll(&queue));

    // At +1000 us, tail silence hasn't reached 1500 us yet; at +1500 us it flushes without waiting 4 ms / 60 ms.
    g_testNowUs += 1000;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 0);
    g_testNowUs += 500;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 1);
    assert(g_units[0].bufferCount == 5);
    assert(g_units[0].buffers[4].bufferType == BUFFER_TYPE_LOST);

    // Frame 2: Also missing final packet, followed 2000 us later by Frame 3 -> Frame 2 flushes immediately on arrival of Frame 3!
    resetCapturedUnits();
    g_testNowUs += 6500;
    for (uint32_t i = 0; i < 2; i++) {
        assert(queueSyntheticPacket(&queue, 2, (uint16_t)(15 + i), 15 + i, 0, 1, 2, i, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x60, false) == RTPF_RET_QUEUED);
    }
    assert(queueSyntheticPacket(&queue, 2, 17, 17, 1, 1, 3, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x61, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 0);
    assert(RtpvNeedsShortPoll(&queue));

    g_testNowUs += 2000;
    assert(queueSyntheticPacket(&queue, 3, 20, 20, 0, 0, 2, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x65, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 2);
    assert(g_units[0].bufferCount == 5);
    assert(g_units[0].buffers[3].bufferType == BUFFER_TYPE_LOST);
    assert(g_units[0].buffers[4].bufferType == BUFFER_TYPE_LOST);

    // Complete Frame 3 cleanly
    assert(queueSyntheticPacket(&queue, 3, 21, 21, 0, 0, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0x66, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 2);
    assert(g_units[1].frameNumber == 3);

    // Frame 4: Missing entire Block 1 when stall timeout hits -> Frame 4 flushes with Block 0 + BUFFER_TYPE_LOST for Block 1!
    resetCapturedUnits();
    g_testNowUs += 8000;
    assert(queueSyntheticPacket(&queue, 4, 24, 24, 0, 1, 2, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x70, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 4, 25, 25, 0, 1, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0x71, false) == RTPF_RET_QUEUED);
    assert(RtpvNeedsShortPoll(&queue));
    g_testNowUs += 1500;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 4);
    assert(g_units[0].bufferCount == 3);
    assert(g_units[0].buffers[2].bufferType == BUFFER_TYPE_LOST);

    // Frame 5: Critical Block 0 incomplete (only shard 1 of 2, shard 0 missing) -> MUST drop Frame 5 cleanly (not partial submit), and Frame 6 decodes!
    resetCapturedUnits();
    g_testNowUs += 8000;
    assert(queueSyntheticPacket(&queue, 5, 31, 31, 0, 0, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0x81, false) == RTPF_RET_QUEUED);
    assert(!RtpvNeedsShortPoll(&queue));
    g_testNowUs += 60000;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 0);
    assert(g_idrRequests == 1); // ControlStream.c's LiRequestIdrFrame() ignores this for PyroWave

    g_testNowUs += 2000;
    assert(queueSyntheticPacket(&queue, 6, 40, 40, 0, 0, 2, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0x90, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 6, 41, 41, 0, 0, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0x91, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 6);

    destroyHarness(&queue);
}

static void testUnrecoverableDetailFecFastFlush(void) {
    RTP_VIDEO_QUEUE queue;
    initHarness(&queue);

    int payloadLen = StreamConfig.packetSize - (int)sizeof(NV_VIDEO_PACKET);

    // Frame 1: Block 0 complete (2 shards), Detail Block 1 has fecPercentage=25 (4 data + 1 parity = 5 total).
    // Lose data shards 1 and 2 (missing=2 > parity=1), receive data shard 0, data shard 3, and parity shard 4.
    // Must flush as partial after 1000 us silence rather than waiting 4 ms or 60 ms.
    assert(queueSyntheticPacket(&queue, 1, 100, 100, 0, 1, 2, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0xA0, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 1, 101, 101, 0, 1, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0xA1, false) == RTPF_RET_QUEUED);

    assert(queueSyntheticPacket(&queue, 1, 102, 102, 1, 1, 4, 0, 25, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0xB0, false) == RTPF_RET_QUEUED);
    // Drop index 1 (seq 103) and index 2 (seq 104)
    assert(queueSyntheticPacket(&queue, 1, 105, 105, 1, 1, 4, 3, 25, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0xB3, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 1, 106, 106, 1, 1, 4, 4, 25, 0, 2, (uint16_t)payloadLen, 0xFF, true) == RTPF_RET_QUEUED);

    assert(g_unitCount == 0);
    assert(RtpvNeedsShortPoll(&queue));

    g_testNowUs += 1000;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 1);
    assert(g_units[0].bufferCount == 6);
    assert(g_units[0].buffers[2].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[2].firstBytes[0] == 0xB0);
    assert(g_units[0].buffers[3].bufferType == BUFFER_TYPE_LOST);
    assert(g_units[0].buffers[4].bufferType == BUFFER_TYPE_LOST);
    assert(g_units[0].buffers[5].bufferType == BUFFER_TYPE_RECORD_START);
    assert(g_units[0].buffers[5].firstBytes[0] == 0xB3);

    // Frame 2: Healthy multi-block frame receiving packets spaced by 500 us must complete cleanly without partial flush
    resetCapturedUnits();
    g_testNowUs += 5000;
    assert(queueSyntheticPacket(&queue, 2, 110, 110, 0, 1, 2, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0xC0, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 2, 111, 111, 0, 1, 2, 1, 0, 0, 2, (uint16_t)payloadLen, 0xC1, false) == RTPF_RET_QUEUED);
    assert(queueSyntheticPacket(&queue, 2, 112, 112, 1, 1, 3, 0, 0, NV_VIDEO_PACKET_EXTRA_FLAG_RECORD_START, 2, (uint16_t)payloadLen, 0xD0, false) == RTPF_RET_QUEUED);
    g_testNowUs += 500;
    RtpvCheckStallTimeout(&queue);
    assert(g_unitCount == 0);
    assert(queueSyntheticPacket(&queue, 2, 113, 113, 1, 1, 3, 1, 0, 0, 2, (uint16_t)payloadLen, 0xD1, false) == RTPF_RET_QUEUED);
    g_testNowUs += 500;
    assert(queueSyntheticPacket(&queue, 2, 114, 114, 1, 1, 3, 2, 0, 0, 2, (uint16_t)payloadLen, 0xD2, false) == RTPF_RET_QUEUED);
    assert(g_unitCount == 1);
    assert(g_units[0].frameNumber == 2);
    for (int i = 0; i < g_units[0].bufferCount; i++) {
        assert(g_units[0].buffers[i].bufferType != BUFFER_TYPE_LOST);
    }

    destroyHarness(&queue);
}

int main(void) {
    testCompleteAndPartialDetailInteriorLoss();
    testLostTailAndMissingCriticalDropRecovery();
    testUnrecoverableDetailFecFastFlush();
    puts("PyroWave partial frame tests passed");
    return 0;
}
