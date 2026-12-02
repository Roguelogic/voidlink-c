#pragma once

#include "Video.h"

typedef struct _RTPV_QUEUE_ENTRY {
    struct _RTPV_QUEUE_ENTRY* next;
    struct _RTPV_QUEUE_ENTRY* prev;
    PRTP_PACKET packet;
    uint64_t receiveTimeUs;
    uint64_t presentationTimeUs;
    uint32_t rtpTimestamp;
    int length;
    bool isParity;
} RTPV_QUEUE_ENTRY, *PRTPV_QUEUE_ENTRY;

typedef struct _RTPV_QUEUE_LIST {
    PRTPV_QUEUE_ENTRY head;
    PRTPV_QUEUE_ENTRY tail;
    uint32_t count;
} RTPV_QUEUE_LIST, *PRTPV_QUEUE_LIST;

#define RTPV_MAX_FEC_BLOCKS 4
#define RTPV_MAX_ACTIVE_FRAMES 2
#define RTPV_RS_CACHE_SIZE 16

struct _reed_solomon;

typedef struct _RTPV_FEC_BLOCK {
    RTPV_QUEUE_LIST pendingList;
    RTPV_QUEUE_LIST completedList;

    uint64_t firstRecvTimeUs;
    uint64_t unrecoverableSinceUs;
    uint32_t bufferLowestSequenceNumber;
    uint32_t bufferHighestSequenceNumber;
    uint32_t bufferFirstParitySequenceNumber;
    uint32_t bufferDataPackets;
    uint32_t bufferParityPackets;
    uint32_t receivedDataPackets;
    uint32_t receivedParityPackets;
    uint32_t receivedHighestSequenceNumber;
    uint32_t fecPercentage;
    uint32_t nextContiguousSequenceNumber;
    uint32_t missingPackets; // # of holes behind receivedHighestSequenceNumber
    uint8_t blockIndex;
    bool initialized;
    bool completed;
    bool useFastQueuePath;
    bool reportedLostBlock;
    bool receivedFinalDataPacket;
} RTPV_FEC_BLOCK, *PRTPV_FEC_BLOCK;

typedef struct _RTPV_FRAME_SLOT {
    RTPV_FEC_BLOCK blocks[RTPV_MAX_FEC_BLOCKS];
    uint32_t frameNumber;
    uint64_t firstRecvTimeUs;
    uint64_t lastRecvTimeUs;
    uint8_t lastBlockNumber;
    uint8_t completedBlockCount;
    bool active;
    bool reportedLostFrame;
} RTPV_FRAME_SLOT, *PRTPV_FRAME_SLOT;

typedef struct _RTPV_RS_CACHE_ENTRY {
    struct _reed_solomon* rs;
    uint16_t dataShards;
    uint16_t parityShards;
    uint32_t lastUsed;
} RTPV_RS_CACHE_ENTRY, *PRTPV_RS_CACHE_ENTRY;

typedef struct _RTP_VIDEO_QUEUE {
    RTPV_FRAME_SLOT frames[RTPV_MAX_ACTIVE_FRAMES];

    uint32_t currentFrameNumber;
    uint32_t highestSeenFrameNumber;

    bool multiFecCapable;

    uint64_t lastOosRecvTimeUs;
    bool receivedOosData;

    RTPV_RS_CACHE_ENTRY rsCache[RTPV_RS_CACHE_SIZE];
    uint32_t rsCacheClock;

    RTP_VIDEO_STATS stats; // the above values are short-lived, this tracks stats for the life of the queue
} RTP_VIDEO_QUEUE, *PRTP_VIDEO_QUEUE;

#define RTPF_RET_QUEUED    0
#define RTPF_RET_REJECTED  1

void RtpvInitializeQueue(PRTP_VIDEO_QUEUE queue);
void RtpvCleanupQueue(PRTP_VIDEO_QUEUE queue);
int RtpvAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry);
uint32_t RtpvGetCurrentFrameNumber(PRTP_VIDEO_QUEUE queue);
bool RtpvHasPendingLookahead(PRTP_VIDEO_QUEUE queue);
bool RtpvNeedsShortPoll(PRTP_VIDEO_QUEUE queue);
void RtpvCheckStallTimeout(PRTP_VIDEO_QUEUE queue);
void RtpvSubmitQueuedPackets(PRTP_VIDEO_QUEUE queue);
