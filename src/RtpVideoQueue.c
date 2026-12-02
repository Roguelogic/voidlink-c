#include "Limelight-internal.h"
#include "rswrapper.h"

#if defined(LC_DEBUG) && !defined(LC_FUZZING)
// This enables FEC validation mode with a synthetic drop
// and recovered packet checks vs the original input. It
// is on by default for debug builds.
//#define FEC_VALIDATION_MODE
//#define FEC_VERBOSE
#endif

// Don't try speculative RFI for 10 seconds after seeing
// an out of order packet or incorrect prediction
#define SPECULATIVE_RFI_COOLDOWN_PERIOD_US 10000000

// Maximum time to wait for late/reordered packets of an incomplete frame
// after packets of a newer frame have started arriving (Wi-Fi A-MPDU retries)
#define RTPV_CROSS_FRAME_REORDER_GRACE_US 4000

// Brief grace before firing speculative loss when missingPackets > parityPackets
// so a single Wi-Fi A-MPDU retry arriving out of order does not falsely nuke a frame
#define RTPV_SPECULATIVE_LOSS_GRACE_US 2000

// Idle/tail stall watchdog threshold: flush an incomplete pending frame as lost
// after this much silence so static desktop updates recover via IDR instead of freezing
#define RTPV_STALL_TIMEOUT_US 60000

// Fast partial-frame flush delay after receiving the final data packet or
// detecting an unrecoverable PyroWave detail FEC block.
#define RTPV_PYROWAVE_PARTIAL_SILENCE_US 1000
// Fast partial-frame silence delay when Block 0 is complete and detail traffic
// stalls (for example, when the final data packet or trailing detail block was lost).
#define RTPV_PYROWAVE_PARTIAL_TAIL_SILENCE_US 1500

// RTP packets use a 90 KHz presentation timestamp clock
#define PTS_DIVISOR 90

static inline uint64_t getMonotonicUs(void) {
    uint64_t nowUs = PltGetMicroseconds();
    return nowUs != 0 ? nowUs : 1;
}

static inline PRTPV_FRAME_SLOT getFrameSlot(PRTP_VIDEO_QUEUE queue, uint32_t frameNumber) {
    return &queue->frames[frameNumber & (RTPV_MAX_ACTIVE_FRAMES - 1)];
}

static void purgeListEntries(PRTPV_QUEUE_LIST list) {
    while (list->head != NULL) {
        PRTPV_QUEUE_ENTRY entry = list->head;
        list->head = entry->next;
        free(entry->packet);
    }

    list->tail = NULL;
    list->count = 0;
}

static void purgeFrameSlot(PRTPV_FRAME_SLOT slot) {
    for (int i = 0; i < RTPV_MAX_FEC_BLOCKS; i++) {
        purgeListEntries(&slot->blocks[i].pendingList);
        purgeListEntries(&slot->blocks[i].completedList);
        memset(&slot->blocks[i], 0, sizeof(slot->blocks[i]));
    }

    slot->frameNumber = 0;
    slot->firstRecvTimeUs = 0;
    slot->lastRecvTimeUs = 0;
    slot->lastBlockNumber = 0;
    slot->completedBlockCount = 0;
    slot->active = false;
    slot->reportedLostFrame = false;
}

static bool hasAnyActiveFrame(PRTP_VIDEO_QUEUE queue) {
    for (int i = 0; i < RTPV_MAX_ACTIVE_FRAMES; i++) {
        if (queue->frames[i].active) {
            return true;
        }
    }
    return false;
}

static bool isFrameComplete(PRTPV_FRAME_SLOT slot) {
    return slot->active && slot->completedBlockCount == (uint8_t)(slot->lastBlockNumber + 1);
}

static inline bool isPyrowaveStream(void) {
    return (NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) != 0;
}

static inline bool canSubmitPartialPyrowaveFrame(PRTPV_FRAME_SLOT frame) {
    return isPyrowaveStream() && frame->active &&
           frame->blocks[0].initialized && frame->blocks[0].completed;
}

static inline bool isPyrowaveBlockUnrecoverable(PRTPV_FEC_BLOCK block) {
    if (!block->initialized || block->completed) {
        return false;
    }
    return block->missingPackets > block->bufferParityPackets;
}

static uint64_t getPyrowavePartialSilenceUs(PRTPV_FRAME_SLOT head) {
    if (!canSubmitPartialPyrowaveFrame(head) || isFrameComplete(head)) {
        return 0;
    }

    PRTPV_FEC_BLOCK last = &head->blocks[head->lastBlockNumber];
    bool hasUnrecoverableDetail = false;
    bool hasRecoverableFecDetail = false;

    for (uint8_t b = 1; b <= head->lastBlockNumber; b++) {
        PRTPV_FEC_BLOCK block = &head->blocks[b];
        if (!block->initialized || block->completed) {
            continue;
        }
        if (isPyrowaveBlockUnrecoverable(block)) {
            hasUnrecoverableDetail = true;
        }
        else if (block->fecPercentage > 0) {
            hasRecoverableFecDetail = true;
        }
    }

    if (hasUnrecoverableDetail) {
        return RTPV_PYROWAVE_PARTIAL_SILENCE_US;
    }
    if (last->initialized && !hasRecoverableFecDetail &&
        (last->completed || last->receivedFinalDataPacket)) {
        return RTPV_PYROWAVE_PARTIAL_SILENCE_US;
    }

    return RTPV_PYROWAVE_PARTIAL_TAIL_SILENCE_US;
}

static bool isPyrowaveFastPartialReady(PRTPV_FRAME_SLOT head) {
    return getPyrowavePartialSilenceUs(head) != 0;
}

static reed_solomon* getCachedReedSolomon(PRTP_VIDEO_QUEUE queue, uint32_t dataShards, uint32_t parityShards) {
    if (dataShards == 0 || parityShards == 0 || dataShards + parityShards > 255) {
        return NULL;
    }

    int emptySlot = -1;
    int lruSlot = 0;
    uint32_t maxAge = 0;

    for (int i = 0; i < RTPV_RS_CACHE_SIZE; i++) {
        PRTPV_RS_CACHE_ENTRY entry = &queue->rsCache[i];
        if (entry->rs != NULL) {
            if (entry->dataShards == dataShards && entry->parityShards == parityShards) {
                entry->lastUsed = ++queue->rsCacheClock;
                return entry->rs;
            }

            uint32_t age = queue->rsCacheClock - entry->lastUsed;
            if (age >= maxAge) {
                maxAge = age;
                lruSlot = i;
            }
        }
        else if (emptySlot < 0) {
            emptySlot = i;
        }
    }

    reed_solomon* rs = reed_solomon_new((int)dataShards, (int)parityShards);
    if (rs == NULL) {
        return NULL;
    }

    int targetSlot = emptySlot >= 0 ? emptySlot : lruSlot;
    if (queue->rsCache[targetSlot].rs != NULL) {
        reed_solomon_release(queue->rsCache[targetSlot].rs);
    }

    queue->rsCache[targetSlot].rs = rs;
    queue->rsCache[targetSlot].dataShards = (uint16_t)dataShards;
    queue->rsCache[targetSlot].parityShards = (uint16_t)parityShards;
    queue->rsCache[targetSlot].lastUsed = ++queue->rsCacheClock;
    return rs;
}

void RtpvInitializeQueue(PRTP_VIDEO_QUEUE queue) {
    reed_solomon_init();
    memset(queue, 0, sizeof(*queue));

    queue->currentFrameNumber = 1;
    queue->multiFecCapable = APP_VERSION_AT_LEAST(7, 1, 431);
}

void RtpvCleanupQueue(PRTP_VIDEO_QUEUE queue) {
    for (int i = 0; i < RTPV_MAX_ACTIVE_FRAMES; i++) {
        purgeFrameSlot(&queue->frames[i]);
    }

    for (int i = 0; i < RTPV_RS_CACHE_SIZE; i++) {
        if (queue->rsCache[i].rs != NULL) {
            reed_solomon_release(queue->rsCache[i].rs);
            queue->rsCache[i].rs = NULL;
        }
    }
}

static void insertEntryIntoList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry->prev == NULL);
    LC_ASSERT(entry->next == NULL);

    if (list->head == NULL) {
        LC_ASSERT(list->count == 0);
        LC_ASSERT(list->tail == NULL);
        list->head = list->tail = entry;
    }
    else {
        LC_ASSERT(list->count != 0);
        PRTPV_QUEUE_ENTRY oldTail = list->tail;
        entry->prev = oldTail;
        LC_ASSERT(oldTail->next == NULL);
        oldTail->next = entry;
        list->tail = entry;
    }

    list->count++;
}

static void removeEntryFromList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry != NULL);
    LC_ASSERT(list->count != 0);
    LC_ASSERT(list->head != NULL);
    LC_ASSERT(list->tail != NULL);

    if (list->head == entry) {
        list->head = entry->next;
    }
    if (list->tail == entry) {
        list->tail = entry->prev;
    }

    if (entry->prev != NULL) {
        LC_ASSERT(entry->prev->next == entry);
        entry->prev->next = entry->next;
    }
    if (entry->next != NULL) {
        LC_ASSERT(entry->next->prev == entry);
        entry->next->prev = entry->prev;
    }

    entry->next = NULL;
    entry->prev = NULL;

    list->count--;
}

static void markOutOfSequence(PRTP_VIDEO_QUEUE queue, uint32_t frameNumber, uint64_t nowUs) {
    queue->lastOosRecvTimeUs = nowUs;
    if (!queue->receivedOosData) {
        Limelog("Leaving speculative RFI mode after OOS video data at frame %u\n", frameNumber);
        queue->receivedOosData = true;
    }
}

static void reportFinalFrameFecStatus(PRTPV_FRAME_SLOT frame, PRTPV_FEC_BLOCK block) {
    SS_FRAME_FEC_STATUS fecStatus;

    fecStatus.frameIndex = BE32(frame->frameNumber);
    fecStatus.highestReceivedSequenceNumber = BE16(block->receivedHighestSequenceNumber);
    fecStatus.nextContiguousSequenceNumber = BE16(block->nextContiguousSequenceNumber);
    fecStatus.missingPacketsBeforeHighestReceived = BE16(block->missingPackets);
    fecStatus.totalDataPackets = BE16(block->bufferDataPackets);
    fecStatus.totalParityPackets = BE16(block->bufferParityPackets);
    fecStatus.receivedDataPackets = BE16(block->receivedDataPackets);
    fecStatus.receivedParityPackets = BE16(block->receivedParityPackets);
    fecStatus.fecPercentage = (uint8_t)block->fecPercentage;
    fecStatus.multiFecBlockIndex = block->blockIndex;
    fecStatus.multiFecBlockCount = (uint8_t)(frame->lastBlockNumber + 1);

    connectionSendFrameFecStatus(&fecStatus);
}

static void logAndPurgeIncompleteFrame(PRTPV_FRAME_SLOT frame) {
    bool loggedBlock = false;

    for (uint8_t b = 0; b <= frame->lastBlockNumber; b++) {
        PRTPV_FEC_BLOCK block = &frame->blocks[b];
        if (block->initialized && !block->completed) {
            reportFinalFrameFecStatus(frame, block);

            if (frame->lastBlockNumber != 0) {
                Limelog("Unrecoverable frame %u (block %u of %u): %u+%u=%u received < %u needed\n",
                        frame->frameNumber, b + 1, frame->lastBlockNumber + 1,
                        block->receivedDataPackets,
                        block->receivedParityPackets,
                        block->pendingList.count,
                        block->bufferDataPackets);
            }
            else {
                Limelog("Unrecoverable frame %u: %u+%u=%u received < %u needed\n",
                        frame->frameNumber,
                        block->receivedDataPackets,
                        block->receivedParityPackets,
                        block->pendingList.count,
                        block->bufferDataPackets);
            }
            loggedBlock = true;
        }
        else if (!block->initialized) {
            if (!loggedBlock) {
                Limelog("Unrecoverable frame %u: missing FEC block %u of %u\n",
                        frame->frameNumber, b + 1, frame->lastBlockNumber + 1);
                loggedBlock = true;
            }
        }
    }

    purgeFrameSlot(frame);
}

// newEntry is contained within the packet buffer so we free the whole entry by freeing entry->packet
static bool queuePacket(PRTP_VIDEO_QUEUE queue, PRTPV_FRAME_SLOT frame, PRTPV_FEC_BLOCK block,
                        PRTPV_QUEUE_ENTRY newEntry, PRTP_PACKET packet, int length,
                        bool isParity, bool isFecRecovery, uint64_t nowUs) {
    PRTPV_QUEUE_ENTRY entry;
    bool outOfSequence;

    LC_ASSERT(!(isFecRecovery && isParity));
    LC_ASSERT(!isBefore16(packet->sequenceNumber, block->nextContiguousSequenceNumber));

    // If the packet is in order, we can take the fast path and avoid having
    // to loop through the whole list. If we get an out of order or missing
    // packet, the fast path will stop working and we'll use the loop instead.
    //
    // NB: It's not enough to just check next contiguous sequence number because
    // it's possible that we hit the OOS path earlier which doesn't update the
    // next contiguous sequence number. If that happens, we need to use the slow
    // path for this entire block to avoid possibly mishandling a duplicate packet.
    if (block->useFastQueuePath && packet->sequenceNumber == block->nextContiguousSequenceNumber) {
        block->nextContiguousSequenceNumber = U16(packet->sequenceNumber + 1);
        outOfSequence = false;
    }
    else {
        outOfSequence = false;

        // Check for duplicates
        entry = block->pendingList.head;
        while (entry != NULL) {
            if (packet->sequenceNumber == entry->packet->sequenceNumber) {
                return false;
            }
            else if (isBefore16(packet->sequenceNumber, entry->packet->sequenceNumber)) {
                outOfSequence = true;
            }

            entry = entry->next;
        }

        // If we make it here, we cannot use the fast queue path for this block because
        // we're about to queue a non-duplicate packet out of order. This will not update
        // nextContiguousSequenceNumber which the fast path relies on.
        block->useFastQueuePath = false;
    }

    newEntry->packet = packet;
    newEntry->length = length;
    newEntry->isParity = isParity;
    newEntry->prev = NULL;
    newEntry->next = NULL;
    newEntry->presentationTimeUs = ((uint64_t)packet->timestamp * 1000) / PTS_DIVISOR;
    newEntry->rtpTimestamp = packet->timestamp;

    // FEC recovery packets are synthesized by us, so don't use them to determine OOS data
    if (!isFecRecovery) {
        if (outOfSequence) {
            // This packet was received after a higher sequence number packet, so note that we
            // received an out of order packet to disable our speculative RFI recovery logic.
            markOutOfSequence(queue, frame->frameNumber, nowUs);
        }
        else if (queue->receivedOosData &&
                 nowUs >= queue->lastOosRecvTimeUs &&
                 nowUs - queue->lastOosRecvTimeUs >= SPECULATIVE_RFI_COOLDOWN_PERIOD_US) {
            Limelog("Entering speculative RFI mode after sequenced video data at frame %u\n",
                    frame->frameNumber);
            queue->receivedOosData = false;
        }
    }

    insertEntryIntoList(&block->pendingList, newEntry);

    return true;
}

static void checkSpeculativeLossForBlock(PRTP_VIDEO_QUEUE queue, PRTPV_FRAME_SLOT frame,
                                         PRTPV_FEC_BLOCK block, uint64_t nowUs) {
    if (isPyrowaveStream() || !block->initialized || block->completed) {
        return;
    }

    unsigned int totalPackets = block->bufferDataPackets + block->bufferParityPackets;
    unsigned int neededPackets = block->bufferDataPackets;

#ifdef FEC_VALIDATION_MODE
    neededPackets += block->fecPercentage ? 1 : 0;
#endif

    if (block->pendingList.count < neededPackets &&
        block->missingPackets > totalPackets - neededPackets) {
        if (block->unrecoverableSinceUs == 0) {
            block->unrecoverableSinceUs = nowUs;
        }

        if (frame->frameNumber == queue->currentFrameNumber &&
            !frame->reportedLostFrame &&
            !queue->receivedOosData &&
            nowUs >= block->unrecoverableSinceUs &&
            nowUs - block->unrecoverableSinceUs >= RTPV_SPECULATIVE_LOSS_GRACE_US) {
            notifyFrameLost(frame->frameNumber, true);
            frame->reportedLostFrame = true;
            block->reportedLostBlock = true;
        }
    }
    else {
        block->unrecoverableSinceUs = 0;
    }
}

static void checkSpeculativeLossForHeadFrame(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
    if (!head->active || head->reportedLostFrame || queue->receivedOosData) {
        return;
    }

    for (uint8_t b = 0; b <= head->lastBlockNumber; b++) {
        checkSpeculativeLossForBlock(queue, head, &head->blocks[b], nowUs);
        if (head->reportedLostFrame) {
            break;
        }
    }
}

// Returns 0 if the block is completely constructed
static int reconstructBlock(PRTP_VIDEO_QUEUE queue, PRTPV_FRAME_SLOT frame, PRTPV_FEC_BLOCK block, uint64_t nowUs) {
    unsigned int totalPackets = block->bufferDataPackets + block->bufferParityPackets;
    unsigned int neededPackets = block->bufferDataPackets;
    int ret;

    LC_ASSERT(totalPackets == U16(block->bufferHighestSequenceNumber - block->bufferLowestSequenceNumber) + 1U);

#ifdef FEC_VALIDATION_MODE
    // We'll need an extra packet to run in FEC validation mode, because we will
    // be "dropping" one below and recovering it using parity. However, some frames
    // are so large that FEC is disabled entirely, so don't wait for parity on those.
    neededPackets += block->fecPercentage ? 1 : 0;
#endif

    LC_ASSERT(totalPackets - neededPackets <= block->bufferParityPackets);

    if (block->pendingList.count < neededPackets) {
        // Track whether missingPackets > parityPackets; wait RTPV_SPECULATIVE_LOSS_GRACE_US
        // before firing speculative loss on the head frame so transient Wi-Fi A-MPDU retries
        // arriving out of order do not falsely discard a recoverable frame.
        checkSpeculativeLossForBlock(queue, frame, block, nowUs);
        if (frame->frameNumber == queue->currentFrameNumber &&
            !frame->reportedLostFrame && !queue->receivedOosData &&
            block->missingPackets <= totalPackets - neededPackets) {
            // Assert that there are enough remaining packets to possibly recover this block.
            LC_ASSERT(neededPackets - block->pendingList.count <= U16(block->bufferHighestSequenceNumber - block->receivedHighestSequenceNumber));
        }

        // Not enough data to recover yet
        return -1;
    }

    block->unrecoverableSinceUs = 0;

    // If we make it here and speculatively reported THIS block lost, we lied to the host.
    LC_ASSERT(block->missingPackets <= block->bufferParityPackets);
    LC_ASSERT(!block->reportedLostBlock || queue->receivedOosData);
    if (block->reportedLostBlock && !queue->receivedOosData) {
        // If it turns out that we lied to the host, stop further speculative RFI requests for a while.
        queue->receivedOosData = true;
        queue->lastOosRecvTimeUs = nowUs;
        Limelog("Leaving speculative RFI mode due to incorrect loss prediction of frame %u\n", frame->frameNumber);
    }

#ifdef FEC_VALIDATION_MODE
    // If FEC is disabled or unsupported for this frame, we must bail early here.
    if ((block->fecPercentage == 0 || AppVersionQuad[0] < 5) &&
            block->receivedDataPackets == block->bufferDataPackets) {
#else
    if (block->receivedDataPackets == block->bufferDataPackets) {
#endif
        // We've received all data packets with no need for FEC.
        return 0;
    }

    if (AppVersionQuad[0] < 5) {
        // Our FEC recovery code doesn't work properly until Gen 5
        Limelog("FEC recovery not supported on Gen %d servers\n",
                AppVersionQuad[0]);
        return -1;
    }

    if (totalPackets > 255) {
        return -3;
    }

    unsigned char* packets[256];
    unsigned char marks[256];
    memset(packets, 0, totalPackets * sizeof(unsigned char*));
    memset(marks, 1, totalPackets * sizeof(unsigned char));

    reed_solomon* rs = getCachedReedSolomon(queue, block->bufferDataPackets, block->bufferParityPackets);

    // This could happen in an OOM condition, but it could also mean the FEC data
    // that we fed to reed_solomon_new() is bogus, so we'll assert to get a better look.
    LC_ASSERT(rs != NULL);
    if (rs == NULL) {
        return -3;
    }

    int receiveSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    int packetBufferSize = receiveSize + (int)sizeof(RTPV_QUEUE_ENTRY);

#ifdef FEC_VALIDATION_MODE
    // Choose a packet to drop
    unsigned int dropIndex = rand() % block->bufferDataPackets;
    PRTP_PACKET droppedRtpPacket = NULL;
    int droppedRtpPacketLength = 0;
#endif

    PRTPV_QUEUE_ENTRY entry = block->pendingList.head;
    while (entry != NULL) {
        unsigned int index = U16(entry->packet->sequenceNumber - block->bufferLowestSequenceNumber);

#ifdef FEC_VALIDATION_MODE
        if (index == dropIndex) {
            // If this was the drop choice, remember the original contents
            // and "drop" it.
            droppedRtpPacket = entry->packet;
            droppedRtpPacketLength = entry->length;
            entry = entry->next;
            continue;
        }
#endif

        // We should never have duplicate packets enqueued
        LC_ASSERT(packets[index] == NULL);
        LC_ASSERT(marks[index] != 0);

        packets[index] = (unsigned char*)entry->packet;
        marks[index] = 0;

        // Set padding to zero
        if (entry->length < receiveSize) {
            memset(&packets[index][entry->length], 0, receiveSize - entry->length);
        }

        entry = entry->next;
    }

    unsigned int i;
    for (i = 0; i < totalPackets; i++) {
        if (marks[i]) {
            packets[i] = malloc(packetBufferSize);
            if (packets[i] == NULL) {
                ret = -4;
                goto cleanup_packets;
            }
        }
    }

    ret = reed_solomon_decode(rs, packets, marks, (int)totalPackets, receiveSize);

    // We should always provide enough parity to recover the missing data successfully.
    // If this fails, something is probably wrong with our FEC state.
    LC_ASSERT(ret == 0);

    if (block->bufferDataPackets != block->receivedDataPackets) {
#ifdef FEC_VERBOSE
        Limelog("Recovered %u video data shards from frame %u\n",
                block->bufferDataPackets - block->receivedDataPackets,
                frame->frameNumber);
#endif

        // Report the final FEC status if we needed to perform a recovery
        reportFinalFrameFecStatus(frame, block);
    }

cleanup_packets:
    ;
    // Defensive guard: if the pending list head was unexpectedly NULL'd between
    // the entry-collection loop and here (suspected upstream data-structure
    // inconsistency observed in the wild as RtpvAddPacket+0xC00 SIGSEGV @ 0x10),
    // fall through to the free-only path instead of crashing on head->packet.
    PRTPV_QUEUE_ENTRY headEntryForRecovery = block->pendingList.head;
    if (ret == 0 && headEntryForRecovery == NULL) {
        Limelog("FEC recovery skipped: pendingList.head is NULL (frame %u)\n",
                frame->frameNumber);
        ret = -5;
    }

    // Pass 1: Populate headers and validate ALL recovered data shards before
    // inserting any of them into pendingList, so a single corrupt shard never
    // leaves partially-inserted recovered packets behind.
    if (ret == 0) {
        int dataOffset = (int)sizeof(RTP_PACKET);
        if (headEntryForRecovery->packet->header & FLAG_EXTENSION) {
            dataOffset += 4; // 2 additional fields
        }

        for (i = 0; i < block->bufferDataPackets; i++) {
            if (!marks[i]) {
                continue;
            }

            PRTP_PACKET rtpPacket = (PRTP_PACKET)packets[i];
            rtpPacket->sequenceNumber = U16(i + block->bufferLowestSequenceNumber);
            rtpPacket->header = headEntryForRecovery->packet->header;
            rtpPacket->timestamp = headEntryForRecovery->packet->timestamp;
            rtpPacket->ssrc = headEntryForRecovery->packet->ssrc;

            PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)rtpPacket) + dataOffset);
            nvPacket->frameIndex = frame->frameNumber;
            nvPacket->multiFecBlocks =
                    (uint8_t)(((frame->lastBlockNumber << 2) | block->blockIndex) << 4);

#ifdef FEC_VALIDATION_MODE
            if (i == dropIndex && droppedRtpPacket != NULL) {
                PNV_VIDEO_PACKET droppedNvPacket = (PNV_VIDEO_PACKET)(((char*)droppedRtpPacket) + dataOffset);
                int droppedDataLength = droppedRtpPacketLength - dataOffset - (int)sizeof(*nvPacket);
                int recoveredDataLength = StreamConfig.packetSize - (int)sizeof(*nvPacket);
                int j;
                int recoveryErrors = 0;

                LC_ASSERT_VT(droppedDataLength <= recoveredDataLength);
                LC_ASSERT_VT(droppedDataLength == recoveredDataLength || (nvPacket->flags & FLAG_EOF));

                LC_ASSERT_VT(nvPacket->flags == droppedNvPacket->flags);
                LC_ASSERT_VT(nvPacket->extraFlags == droppedNvPacket->extraFlags);
                LC_ASSERT_VT(nvPacket->frameIndex == droppedNvPacket->frameIndex);
                LC_ASSERT_VT(nvPacket->streamPacketIndex == droppedNvPacket->streamPacketIndex);
                LC_ASSERT_VT(!queue->multiFecCapable || nvPacket->multiFecBlocks == droppedNvPacket->multiFecBlocks);

                if (memcmp(nvPacket + 1, droppedNvPacket + 1, droppedDataLength)) {
                    unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                    unsigned char* expectedData = (unsigned char*)(droppedNvPacket + 1);
                    for (j = 0; j < droppedDataLength; j++) {
                        if (actualData[j] != expectedData[j]) {
                            Limelog("Recovery error at %d: expected 0x%02x, actual 0x%02x\n",
                                    j, expectedData[j], actualData[j]);
                            recoveryErrors++;
                        }
                    }
                }

                for (j = droppedDataLength; j < recoveredDataLength; j++) {
                    unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                    if (actualData[j] != 0) {
                        Limelog("Recovery error at %d: expected 0x00, actual 0x%02x\n",
                                j, actualData[j]);
                        recoveryErrors++;
                    }
                }

                LC_ASSERT_VT(recoveryErrors == 0);

                // Fake drop: discard recovered copy so it is not queued
                free(packets[i]);
                packets[i] = NULL;
                marks[i] = 0;
                continue;
            }
#endif

            // Rudimentary sanity checks on recovered packets
            if ((i == 0 && !(nvPacket->flags & FLAG_SOF)) ||
                (i == block->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_EOF)) ||
                (i > 0 && i < block->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_CONTAINS_PIC_DATA)) ||
                (nvPacket->flags & ~(FLAG_SOF | FLAG_EOF | FLAG_CONTAINS_PIC_DATA))) {
                Limelog("FEC recovery returned corrupt packet %u (frame %u)\n",
                        rtpPacket->sequenceNumber, frame->frameNumber);
                ret = -1;
                break;
            }
        }
    }

    // Pass 2: Either queue all validated data shards (freeing parity shards) or free all recovered buffers
    if (ret == 0) {
        int dataOffset = (int)sizeof(RTP_PACKET);
        if (headEntryForRecovery->packet->header & FLAG_EXTENSION) {
            dataOffset += 4;
        }

        for (i = 0; i < totalPackets; i++) {
            if (!marks[i]) {
                continue;
            }

            if (i < block->bufferDataPackets) {
                PRTPV_QUEUE_ENTRY queueEntry = (PRTPV_QUEUE_ENTRY)&packets[i][receiveSize];
                PRTP_PACKET rtpPacket = (PRTP_PACKET)packets[i];
                LC_ASSERT(isBefore16(rtpPacket->sequenceNumber, block->bufferFirstParitySequenceNumber));
                queuePacket(queue, frame, block, queueEntry, rtpPacket,
                            StreamConfig.packetSize + dataOffset, false, true, nowUs);
            }
            else if (packets[i] != NULL) {
                free(packets[i]);
            }
        }
    }
    else {
        for (i = 0; i < totalPackets; i++) {
            if (marks[i] && packets[i] != NULL) {
                free(packets[i]);
            }
        }
    }

    return ret;
}

static void stageCompleteFecBlock(PRTPV_FRAME_SLOT frame, PRTPV_FEC_BLOCK block) {
    LC_ASSERT(frame->firstRecvTimeUs != 0);

    if (block->useFastQueuePath) {
        // Fast path: all packets arrived strictly in sequence
        unsigned int nextSeqNum = block->bufferLowestSequenceNumber;
        while (block->pendingList.head != NULL) {
            PRTPV_QUEUE_ENTRY entry = block->pendingList.head;
            removeEntryFromList(&block->pendingList, entry);

            if (entry->isParity) {
                free(entry->packet);
                continue;
            }

            LC_ASSERT(entry->packet->sequenceNumber == nextSeqNum);
            entry->receiveTimeUs = frame->firstRecvTimeUs;
            insertEntryIntoList(&block->completedList, entry);
            nextSeqNum = U16(nextSeqNum + 1);
        }
    }
    else {
        // O(N) bucketed staging for out-of-order and FEC-recovered blocks
        PRTPV_QUEUE_ENTRY stackOrdered[256];
        PRTPV_QUEUE_ENTRY* ordered;

        if (block->bufferDataPackets <= 256) {
            ordered = stackOrdered;
            memset(ordered, 0, block->bufferDataPackets * sizeof(PRTPV_QUEUE_ENTRY));
        }
        else {
            ordered = calloc(block->bufferDataPackets, sizeof(PRTPV_QUEUE_ENTRY));
        }

        if (ordered != NULL) {
            while (block->pendingList.head != NULL) {
                PRTPV_QUEUE_ENTRY entry = block->pendingList.head;
                removeEntryFromList(&block->pendingList, entry);

                if (entry->isParity) {
                    free(entry->packet);
                    continue;
                }

                unsigned int index = U16(entry->packet->sequenceNumber - block->bufferLowestSequenceNumber);
                LC_ASSERT(index < block->bufferDataPackets);
                if (index < block->bufferDataPackets && ordered[index] == NULL) {
                    ordered[index] = entry;
                }
                else {
                    free(entry->packet);
                }
            }

            for (unsigned int i = 0; i < block->bufferDataPackets; i++) {
                LC_ASSERT(ordered[i] != NULL);
                if (ordered[i] != NULL) {
                    ordered[i]->receiveTimeUs = frame->firstRecvTimeUs;
                    insertEntryIntoList(&block->completedList, ordered[i]);
                }
            }

            if (ordered != stackOrdered) {
                free(ordered);
            }
        }
        else {
            // OOM fallback for >256-packet non-FEC blocks: preserve linear selection ordering
            unsigned int nextSeqNum = block->bufferLowestSequenceNumber;
            while (block->pendingList.count > 0) {
                PRTPV_QUEUE_ENTRY entry = block->pendingList.head;
                unsigned int lowestSeq = entry->packet->sequenceNumber;

                do {
                    if (entry->isParity) {
                        PRTPV_QUEUE_ENTRY parityEntry = entry;
                        entry = parityEntry->next;
                        removeEntryFromList(&block->pendingList, parityEntry);
                        free(parityEntry->packet);
                        continue;
                    }

                    if (entry->packet->sequenceNumber == nextSeqNum) {
                        removeEntryFromList(&block->pendingList, entry);
                        entry->receiveTimeUs = frame->firstRecvTimeUs;
                        insertEntryIntoList(&block->completedList, entry);
                        break;
                    }
                    else if (isBefore16(entry->packet->sequenceNumber, lowestSeq)) {
                        lowestSeq = entry->packet->sequenceNumber;
                    }

                    entry = entry->next;
                } while (entry != NULL);

                nextSeqNum = (entry == NULL) ? lowestSeq : U16(nextSeqNum + 1);
            }
        }
    }

    LC_ASSERT(block->pendingList.head == NULL);
    LC_ASSERT(block->pendingList.tail == NULL);
    LC_ASSERT(block->pendingList.count == 0);

    block->completed = true;
    frame->completedBlockCount++;
}

static void submitCompletedFrameSlot(PRTP_VIDEO_QUEUE queue, PRTPV_FRAME_SLOT frame) {
    LC_ASSERT(frame->active);
    LC_ASSERT(frame->frameNumber == queue->currentFrameNumber);
    LC_ASSERT(isFrameComplete(frame));

    for (uint8_t b = 0; b <= frame->lastBlockNumber; b++) {
        PRTPV_FEC_BLOCK block = &frame->blocks[b];
        LC_ASSERT(block->completed);
        LC_ASSERT(block->pendingList.count == 0);

        while (block->completedList.count > 0) {
            PRTPV_QUEUE_ENTRY entry = block->completedList.head;

            // Parity packets should have been removed by stageCompleteFecBlock()
            LC_ASSERT(!entry->isParity);

            // Submit this packet for decoding. It will own freeing the entry now.
            removeEntryFromList(&block->completedList, entry);
            queueRtpPacket(entry);
        }
    }

    // All lists are now empty; reset frame slot metadata
    for (uint8_t b = 0; b <= frame->lastBlockNumber; b++) {
        memset(&frame->blocks[b], 0, sizeof(frame->blocks[b]));
    }
    frame->frameNumber = 0;
    frame->firstRecvTimeUs = 0;
    frame->lastRecvTimeUs = 0;
    frame->lastBlockNumber = 0;
    frame->completedBlockCount = 0;
    frame->active = false;
    frame->reportedLostFrame = false;

    queue->currentFrameNumber++;
}

static void submitPartialPyrowaveFrameSlot(PRTP_VIDEO_QUEUE queue, PRTPV_FRAME_SLOT frame) {
    LC_ASSERT(canSubmitPartialPyrowaveFrame(frame));
    LC_ASSERT(frame->frameNumber == queue->currentFrameNumber);

    int lostPayloadLength = StreamConfig.packetSize - (int)sizeof(NV_VIDEO_PACKET);
    if (lostPayloadLength < 0) {
        lostPayloadLength = 0;
    }

    for (uint8_t b = 0; b <= frame->lastBlockNumber; b++) {
        PRTPV_FEC_BLOCK block = &frame->blocks[b];
        if (block->completed) {
            LC_ASSERT(block->pendingList.count == 0);
            while (block->completedList.count > 0) {
                PRTPV_QUEUE_ENTRY entry = block->completedList.head;
                LC_ASSERT(!entry->isParity);
                removeEntryFromList(&block->completedList, entry);
                queueRtpPacket(entry);
            }
        }
        else if (block->initialized) {
            reportFinalFrameFecStatus(frame, block);

            PRTPV_QUEUE_ENTRY stackOrdered[256];
            PRTPV_QUEUE_ENTRY* ordered = NULL;
            if (block->bufferDataPackets <= 256) {
                ordered = stackOrdered;
                memset(ordered, 0, block->bufferDataPackets * sizeof(PRTPV_QUEUE_ENTRY));
            }
            else {
                ordered = calloc(block->bufferDataPackets, sizeof(PRTPV_QUEUE_ENTRY));
            }

            if (ordered == NULL) {
                purgeListEntries(&block->pendingList);
                purgeListEntries(&block->completedList);
                bool isLast = (b == frame->lastBlockNumber);
                queueLostRtpPacket(frame->frameNumber, b, frame->lastBlockNumber, isLast, lostPayloadLength);
                continue;
            }

            while (block->pendingList.head != NULL) {
                PRTPV_QUEUE_ENTRY entry = block->pendingList.head;
                removeEntryFromList(&block->pendingList, entry);

                if (entry->isParity) {
                    free(entry->packet);
                    continue;
                }

                unsigned int index = U16(entry->packet->sequenceNumber - block->bufferLowestSequenceNumber);
                if (index < block->bufferDataPackets && ordered[index] == NULL) {
                    ordered[index] = entry;
                }
                else {
                    free(entry->packet);
                }
            }

            for (unsigned int i = 0; i < block->bufferDataPackets; i++) {
                bool isLast = (b == frame->lastBlockNumber && i == block->bufferDataPackets - 1);
                if (ordered[i] != NULL) {
                    ordered[i]->receiveTimeUs = frame->firstRecvTimeUs;
                    queueRtpPacket(ordered[i]);
                }
                else {
                    queueLostRtpPacket(frame->frameNumber, b, frame->lastBlockNumber, isLast, lostPayloadLength);
                }
            }

            if (ordered != stackOrdered) {
                free(ordered);
            }
        }
        else {
            bool isLast = (b == frame->lastBlockNumber);
            queueLostRtpPacket(frame->frameNumber, b, frame->lastBlockNumber, isLast, lostPayloadLength);
        }
    }

    for (uint8_t b = 0; b <= frame->lastBlockNumber; b++) {
        memset(&frame->blocks[b], 0, sizeof(frame->blocks[b]));
    }
    frame->frameNumber = 0;
    frame->firstRecvTimeUs = 0;
    frame->lastRecvTimeUs = 0;
    frame->lastBlockNumber = 0;
    frame->completedBlockCount = 0;
    frame->active = false;
    frame->reportedLostFrame = false;

    queue->currentFrameNumber++;
}

static void drainCompletedHeadFrames(PRTP_VIDEO_QUEUE queue) {
    for (;;) {
        PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
        if (!isFrameComplete(head)) {
            break;
        }
        submitCompletedFrameSlot(queue, head);
    }
}

static void dropHeadFrame(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
    bool alreadyReported = (head->active && head->reportedLostFrame);

    if (canSubmitPartialPyrowaveFrame(head)) {
        submitPartialPyrowaveFrameSlot(queue, head);
        drainCompletedHeadFrames(queue);
        checkSpeculativeLossForHeadFrame(queue, nowUs);
        return;
    }

    if (head->active) {
        logAndPurgeIncompleteFrame(head);
    }

    if (!alreadyReported) {
        notifyFrameLost(queue->currentFrameNumber, false);
    }
    else {
        // A prior speculative loss notification may have been rate-limited (LAN burst)
        // or deferred (WAN); now that loss is confirmed, trigger any deferred IDR.
        checkDeferredIdrRequest(true);
    }

    queue->currentFrameNumber++;
    drainCompletedHeadFrames(queue);
    checkSpeculativeLossForHeadFrame(queue, nowUs);
}

static void advanceWindowForFrame(PRTP_VIDEO_QUEUE queue, uint32_t targetFrame, uint64_t nowUs) {
    bool pendingLossToReport = false;
    bool hadAlreadyReportedDrop = false;
    uint32_t lastLostFrame = 0;

    while (isBefore32(queue->currentFrameNumber + RTPV_MAX_ACTIVE_FRAMES - 1, targetFrame) &&
           hasAnyActiveFrame(queue)) {
        PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
        if (canSubmitPartialPyrowaveFrame(head)) {
            if (pendingLossToReport) {
                notifyFrameLost(lastLostFrame, false);
                pendingLossToReport = false;
                hadAlreadyReportedDrop = false;
            }
            else if (hadAlreadyReportedDrop) {
                checkDeferredIdrRequest(true);
                hadAlreadyReportedDrop = false;
            }
            submitPartialPyrowaveFrameSlot(queue, head);
            drainCompletedHeadFrames(queue);
            continue;
        }

        bool alreadyReported = (head->active && head->reportedLostFrame);

        if (head->active) {
            logAndPurgeIncompleteFrame(head);
        }

        if (!alreadyReported) {
            pendingLossToReport = true;
            lastLostFrame = queue->currentFrameNumber;
        }
        else {
            hadAlreadyReportedDrop = true;
        }

        queue->currentFrameNumber++;

        // If the new head frame is already complete, notify preceding loss
        // BEFORE submitting it to the depacketizer.
        PRTPV_FRAME_SLOT newHead = getFrameSlot(queue, queue->currentFrameNumber);
        if (isFrameComplete(newHead)) {
            if (pendingLossToReport) {
                notifyFrameLost(lastLostFrame, false);
                pendingLossToReport = false;
                hadAlreadyReportedDrop = false;
            }
            else if (hadAlreadyReportedDrop) {
                checkDeferredIdrRequest(true);
                hadAlreadyReportedDrop = false;
            }
            drainCompletedHeadFrames(queue);
        }
    }

    // If no active frames remain and targetFrame is ahead, jump in O(1)
    if (!hasAnyActiveFrame(queue) && isBefore32(queue->currentFrameNumber, targetFrame)) {
        pendingLossToReport = true;
        lastLostFrame = targetFrame - 1;
        queue->currentFrameNumber = targetFrame;
    }

    if (pendingLossToReport) {
        notifyFrameLost(lastLostFrame, false);
    }
    else if (hadAlreadyReportedDrop) {
        checkDeferredIdrRequest(true);
    }

    checkSpeculativeLossForHeadFrame(queue, nowUs);
}

static void checkCrossFrameGraceTimeout(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    for (;;) {
        PRTPV_FRAME_SLOT nextSlot = getFrameSlot(queue, queue->currentFrameNumber + 1);
        if (!nextSlot->active) {
            break;
        }

        LC_ASSERT(nextSlot->frameNumber == queue->currentFrameNumber + 1);
        if (nowUs >= nextSlot->firstRecvTimeUs &&
            nowUs - nextSlot->firstRecvTimeUs >= RTPV_CROSS_FRAME_REORDER_GRACE_US) {
            dropHeadFrame(queue, nowUs);
        }
        else {
            break;
        }
    }
}

uint32_t RtpvGetCurrentFrameNumber(PRTP_VIDEO_QUEUE queue) {
    return queue->currentFrameNumber;
}

bool RtpvHasPendingLookahead(PRTP_VIDEO_QUEUE queue) {
    PRTPV_FRAME_SLOT nextSlot = getFrameSlot(queue, queue->currentFrameNumber + 1);
    return nextSlot->active;
}

bool RtpvNeedsShortPoll(PRTP_VIDEO_QUEUE queue) {
    if (RtpvHasPendingLookahead(queue)) {
        return true;
    }

    PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
    if (isPyrowaveFastPartialReady(head)) {
        return true;
    }

    if (head->active && !head->reportedLostFrame && !queue->receivedOosData) {
        for (uint8_t b = 0; b <= head->lastBlockNumber; b++) {
            if (head->blocks[b].initialized && !head->blocks[b].completed &&
                head->blocks[b].unrecoverableSinceUs != 0) {
                return true;
            }
        }
    }

    return false;
}

void RtpvCheckStallTimeout(PRTP_VIDEO_QUEUE queue) {
    if (!hasAnyActiveFrame(queue)) {
        // Even with no pending packets, retry any confirmed rate-limited IDR
        // once its cooldown elapses so a static screen cannot stall after burst loss.
        checkDeferredIdrRequest(false);
        return;
    }

    uint64_t nowUs = getMonotonicUs();

    // Flush PyroWave partial frames promptly once Block 0 is complete and detail
    // recovery is either unrecoverable or silent past the partial silence window.
    while (hasAnyActiveFrame(queue)) {
        PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
        uint64_t partialSilenceUs = getPyrowavePartialSilenceUs(head);
        if (partialSilenceUs != 0 &&
            nowUs >= head->lastRecvTimeUs &&
            nowUs - head->lastRecvTimeUs >= partialSilenceUs) {
            dropHeadFrame(queue, nowUs);
        }
        else {
            break;
        }
    }

    // First check if any unrecoverable block on the head frame has outlived the
    // brief speculative reorder grace window.
    checkSpeculativeLossForHeadFrame(queue, nowUs);

    // Expire any incomplete head frame that has exceeded the cross-frame
    // reorder grace window while a newer lookahead frame is already buffered.
    checkCrossFrameGraceTimeout(queue, nowUs);

    // Then check if the head frame has been sitting incomplete with no packets
    // arriving past the idle/tail stall watchdog threshold (e.g., static screen).
    while (hasAnyActiveFrame(queue)) {
        PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
        if (head->active &&
            nowUs >= head->lastRecvTimeUs &&
            nowUs - head->lastRecvTimeUs >= RTPV_STALL_TIMEOUT_US) {
            Limelog("Stall watchdog: flushing incomplete frame %u after %llu ms idle\n",
                    head->frameNumber,
                    (unsigned long long)((nowUs - head->lastRecvTimeUs) / 1000));
            dropHeadFrame(queue, nowUs);
            checkCrossFrameGraceTimeout(queue, nowUs);
        }
        else {
            break;
        }
    }

    checkDeferredIdrRequest(false);
}

int RtpvAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry) {
    // FLAG_EXTENSION is required for all supported versions of GFE.
    LC_ASSERT_VT(packet->header & FLAG_EXTENSION);

    int dataOffset = (int)sizeof(*packet);
    if (packet->header & FLAG_EXTENSION) {
        dataOffset += 4; // 2 additional fields
    }

    if (length < dataOffset + (int)sizeof(NV_VIDEO_PACKET)) {
        // Reject packets that are too small to fit a NV_VIDEO_PACKET header
        return RTPF_RET_REJECTED;
    }

    PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)packet) + dataOffset);

    nvPacket->streamPacketIndex = LE32(nvPacket->streamPacketIndex);
    nvPacket->frameIndex = LE32(nvPacket->frameIndex);
    nvPacket->fecInfo = LE32(nvPacket->fecInfo);

    // For legacy servers, we'll fixup the reserved data so that it looks like
    // it's a single FEC frame from a multi-FEC capable server. This allows us
    // to make our parsing logic simpler.
    if (!queue->multiFecCapable) {
        nvPacket->multiFecFlags = 0x10;
        nvPacket->multiFecBlocks = 0x00;
    }

    uint32_t fecIndex = (nvPacket->fecInfo & 0x3FF000) >> 12;
    uint32_t dataPackets = (nvPacket->fecInfo & 0xFFC00000) >> 22;
    uint32_t fecPercentage = (nvPacket->fecInfo & 0xFF0) >> 4;
    uint32_t parityPackets = (dataPackets * fecPercentage + 99) / 100;
    uint32_t totalPackets = dataPackets + parityPackets;
    uint8_t fecCurrentBlockNumber = (nvPacket->multiFecBlocks >> 4) & 0x3;
    uint8_t fecLastBlockNumber = (nvPacket->multiFecBlocks >> 6) & 0x3;

    if (dataPackets == 0 || fecCurrentBlockNumber > fecLastBlockNumber || fecIndex >= totalPackets) {
        return RTPF_RET_REJECTED;
    }

#ifndef LC_FUZZING
    if (isBefore32(nvPacket->frameIndex, queue->currentFrameNumber)) {
        // Reject frames behind our current frame number
        return RTPF_RET_REJECTED;
    }
#else
    if (isBefore32(nvPacket->frameIndex, queue->currentFrameNumber)) {
        for (int i = 0; i < RTPV_MAX_ACTIVE_FRAMES; i++) {
            if (queue->frames[i].active) {
                purgeFrameSlot(&queue->frames[i]);
            }
        }
        queue->currentFrameNumber = nvPacket->frameIndex;
    }
#endif

    uint64_t nowUs = getMonotonicUs();

    // Expire any cross-frame grace window, PyroWave partial silence, or stalled head frame
    if (nvPacket->frameIndex != queue->currentFrameNumber) {
        PRTPV_FRAME_SLOT head = getFrameSlot(queue, queue->currentFrameNumber);
        uint64_t partialSilenceUs = getPyrowavePartialSilenceUs(head);
        if (partialSilenceUs != 0 &&
            nowUs >= head->lastRecvTimeUs &&
            nowUs - head->lastRecvTimeUs >= partialSilenceUs) {
            dropHeadFrame(queue, nowUs);
        }
        else if (RtpvHasPendingLookahead(queue)) {
            checkCrossFrameGraceTimeout(queue, nowUs);
        }
        if (nvPacket->frameIndex != queue->currentFrameNumber) {
            head = getFrameSlot(queue, queue->currentFrameNumber);
            if (head->active &&
                nowUs >= head->lastRecvTimeUs &&
                nowUs - head->lastRecvTimeUs >= RTPV_STALL_TIMEOUT_US) {
                dropHeadFrame(queue, nowUs);
            }
        }
    }

    // Re-check after possible grace/stall expiry
    if (isBefore32(nvPacket->frameIndex, queue->currentFrameNumber)) {
        return RTPF_RET_REJECTED;
    }

    // If the incoming frame falls beyond our bounded active frame window, evict old frame(s)
    if (isBefore32(queue->currentFrameNumber + RTPV_MAX_ACTIVE_FRAMES - 1, nvPacket->frameIndex)) {
        advanceWindowForFrame(queue, nvPacket->frameIndex, nowUs);
    }

    LC_ASSERT(!isBefore32(nvPacket->frameIndex, queue->currentFrameNumber));
    LC_ASSERT(!isBefore32(queue->currentFrameNumber + RTPV_MAX_ACTIVE_FRAMES - 1, nvPacket->frameIndex));

    PRTPV_FRAME_SLOT frame = getFrameSlot(queue, nvPacket->frameIndex);

    // Detect cross-frame out-of-order arrival
    if (queue->highestSeenFrameNumber != 0 && isBefore32(nvPacket->frameIndex, queue->highestSeenFrameNumber)) {
        markOutOfSequence(queue, nvPacket->frameIndex, nowUs);
    }

    if (!frame->active) {
        frame->active = true;
        frame->frameNumber = nvPacket->frameIndex;
        frame->firstRecvTimeUs = nowUs;
        frame->lastRecvTimeUs = nowUs;
        frame->lastBlockNumber = fecLastBlockNumber;
        frame->completedBlockCount = 0;
        frame->reportedLostFrame = false;

        // Notify the control stream monotonically about the highest frame seen
        if (queue->highestSeenFrameNumber == 0 ||
            isBefore32(queue->highestSeenFrameNumber, nvPacket->frameIndex)) {
            queue->highestSeenFrameNumber = nvPacket->frameIndex;
            connectionSawFrame(nvPacket->frameIndex);
        }
    }
    else {
        LC_ASSERT(frame->frameNumber == nvPacket->frameIndex);
        LC_ASSERT_VT(fecLastBlockNumber == frame->lastBlockNumber);
        if (fecLastBlockNumber != frame->lastBlockNumber) {
            return RTPF_RET_REJECTED;
        }
        frame->lastRecvTimeUs = nowUs;
    }

    PRTPV_FEC_BLOCK block = &frame->blocks[fecCurrentBlockNumber];
    if (block->completed) {
        // Already completed/reconstructed this FEC block (late parity or duplicate)
        return RTPF_RET_REJECTED;
    }

    // Detect cross-FEC-block out-of-order arrival within the same frame
    for (uint8_t b = fecCurrentBlockNumber + 1; b <= frame->lastBlockNumber; b++) {
        if (frame->blocks[b].initialized) {
            markOutOfSequence(queue, frame->frameNumber, nowUs);
            break;
        }
    }

    if (!block->initialized) {
        block->initialized = true;
        block->completed = false;
        block->blockIndex = fecCurrentBlockNumber;
        block->firstRecvTimeUs = nowUs;
        block->unrecoverableSinceUs = 0;
        block->bufferLowestSequenceNumber = U16(packet->sequenceNumber - fecIndex);
        block->nextContiguousSequenceNumber = block->bufferLowestSequenceNumber;
        block->receivedDataPackets = 0;
        block->receivedParityPackets = 0;
        block->receivedHighestSequenceNumber = 0;
        block->missingPackets = 0;
        block->useFastQueuePath = true;
        block->reportedLostBlock = false;
        block->receivedFinalDataPacket = false;
        block->bufferDataPackets = dataPackets;
        block->fecPercentage = fecPercentage;
        block->bufferParityPackets = parityPackets;
        block->bufferFirstParitySequenceNumber = U16(block->bufferLowestSequenceNumber + block->bufferDataPackets);
        block->bufferHighestSequenceNumber = U16(block->bufferFirstParitySequenceNumber + block->bufferParityPackets - 1);

        queue->stats.packetCountVideo += block->bufferDataPackets;
        queue->stats.packetCountFec += block->bufferParityPackets;
    }
    else {
        if (isBefore16(packet->sequenceNumber, block->nextContiguousSequenceNumber)) {
            // Reject packets behind this block's contiguous sequence number
            return RTPF_RET_REJECTED;
        }

        if (isBefore16(block->bufferHighestSequenceNumber, packet->sequenceNumber)) {
            // Reject packets above this block's valid sequence number range
            return RTPF_RET_REJECTED;
        }

        LC_ASSERT_VT(!block->fecPercentage || U16(packet->sequenceNumber - fecIndex) == block->bufferLowestSequenceNumber);
        LC_ASSERT_VT(fecPercentage == block->fecPercentage);
        LC_ASSERT_VT(dataPackets == block->bufferDataPackets);
        if (dataPackets != block->bufferDataPackets || fecPercentage != block->fecPercentage) {
            return RTPF_RET_REJECTED;
        }
    }

    // Verify that the legacy non-multi-FEC compatibility code works
    LC_ASSERT_VT(queue->multiFecCapable || fecCurrentBlockNumber == 0);
    LC_ASSERT_VT(queue->multiFecCapable || frame->lastBlockNumber == 0);

    LC_ASSERT_VT((nvPacket->flags & FLAG_EOF) || length - dataOffset == StreamConfig.packetSize);
    if (!queuePacket(queue, frame, block, packetEntry, packet, length,
                     !isBefore16(packet->sequenceNumber, block->bufferFirstParitySequenceNumber),
                     false, nowUs)) {
        return RTPF_RET_REJECTED;
    }

    // Update total missing packet count for this FEC block
    if (block->pendingList.count == 1) {
        // Initialize counts and highest seqnum on the first packet
        LC_ASSERT(block->missingPackets == 0);
        LC_ASSERT(block->receivedHighestSequenceNumber == 0);
        block->missingPackets += U16(packet->sequenceNumber - block->bufferLowestSequenceNumber);
        block->receivedHighestSequenceNumber = packet->sequenceNumber;
    }
    else if (isBefore16(block->receivedHighestSequenceNumber, packet->sequenceNumber)) {
        // If we receive a packet above the highest sequence number,
        // adjust our missing packets count based on that new sequence number.
        block->missingPackets += U16(packet->sequenceNumber - block->receivedHighestSequenceNumber - 1);
        block->receivedHighestSequenceNumber = packet->sequenceNumber;
    }
    else {
        // If we receive a packet behind the highest sequence number, but
        // queuePacket() accepted it, we must have received a missing packet.
        LC_ASSERT(block->missingPackets > 0);
        block->missingPackets--;
    }

    // We explicitly assert less-than because we know we received at least one packet (this one)
    LC_ASSERT(block->missingPackets < block->bufferDataPackets + block->bufferParityPackets);

    if (isBefore16(packet->sequenceNumber, block->bufferFirstParitySequenceNumber)) {
        block->receivedDataPackets++;
        LC_ASSERT(block->receivedDataPackets <= block->bufferDataPackets);
        if (fecIndex == block->bufferDataPackets - 1) {
            block->receivedFinalDataPacket = true;
        }
    }
    else {
        block->receivedParityPackets++;
        LC_ASSERT(block->receivedParityPackets <= block->bufferParityPackets);
    }

    // Try to reconstruct this FEC block. If we haven't received enough packets,
    // this will fail and we'll keep waiting.
    if (reconstructBlock(queue, frame, block, nowUs) == 0) {
        // Stage the complete FEC block immediately in O(N) and free any parity shards
        stageCompleteFecBlock(frame, block);

        // Emit completed frame(s) immediately in order with 0 ms added delay
        if (isFrameComplete(frame) && frame->frameNumber == queue->currentFrameNumber) {
            drainCompletedHeadFrames(queue);
            checkSpeculativeLossForHeadFrame(queue, nowUs);
        }
    }
    else if (frame->frameNumber == queue->currentFrameNumber) {
        // Check if another block on the head frame has outlived its speculative grace window
        checkSpeculativeLossForHeadFrame(queue, nowUs);
    }

    return RTPF_RET_QUEUED;
}
