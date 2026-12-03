// Copyright 2015-2023 Bloomberg Finance L.P.
// SPDX-License-Identifier: Apache-2.0
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <bmqp_storageeventbuilder.h>

// BMQ
#include <bmqp_event.h>
#include <bmqp_storagemessageiterator.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlbb_blobutil.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bdlbb_simpleblobbufferfactory.h>
#include <bdlf_bind.h>
#include <bdlmt_threadpool.h>
#include <bsl_cstring.h>  // for bsl::strlen
#include <bsl_iostream.h>
#include <bsl_limits.h>
#include <bsl_memory.h>
#include <bslma_newdeleteallocator.h>
#include <bslma_testallocator.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bslmt_barrier.h>
#include <bslmt_latch.h>
#include <bslmt_threadattributes.h>
#include <bsls_timeutil.h>
#include <bsls_types.h>

// TEST DRIVER
#include <bmqtst_table.h>
#include <bmqtst_testhelper.h>
#include <bsl_vector.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

const int k_RECORD_SIZE = 48;  // Size of a journal record.  Must be 4byte
                               // aligned.

struct Data {
    // DATA
    bmqp::StorageMessageType::Enum d_messageType;

    int d_flags;

    int d_spv;
    // storage protocol version

    unsigned int d_pid;

    unsigned int d_journalOffsetWords;

    char d_recordBuffer[k_RECORD_SIZE];

    bsl::string d_payload;
    // empty unless d_messageType == e_DATA
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(Data, bslma::UsesBslmaAllocator)

    // CREATORS
    Data(bslma::Allocator* allocator);
    Data(const Data& other, bslma::Allocator* allocator);
};

Data::Data(bslma::Allocator* allocator)
: d_payload(allocator)
{
    // NOTHING
}

Data::Data(const Data& other, bslma::Allocator* allocator)
: d_messageType(other.d_messageType)
, d_flags(other.d_flags)
, d_spv(other.d_spv)
, d_pid(other.d_pid)
, d_journalOffsetWords(other.d_journalOffsetWords)
, d_payload(other.d_payload, allocator)
{
    bsl::memcpy(d_recordBuffer, other.d_recordBuffer, k_RECORD_SIZE);
}

bmqt::EventBuilderResult::Enum appendMessage(unsigned int               index,
                                             bmqp::StorageEventBuilder* seb,
                                             bsl::vector<Data>* dataVec,
                                             bslma::Allocator*  allocator)
{
    Data D(allocator);

    unsigned int remainder = index % 6;
    if (0 == remainder) {
        D.d_messageType = bmqp::StorageMessageType::e_DATA;
    }
    else if (1 == remainder) {
        D.d_messageType = bmqp::StorageMessageType::e_QLIST;
    }
    else if (2 == remainder) {
        D.d_messageType = bmqp::StorageMessageType::e_CONFIRM;
    }
    else if (3 == remainder) {
        D.d_messageType = bmqp::StorageMessageType::e_DELETION;
    }
    else if (4 == remainder) {
        D.d_messageType = bmqp::StorageMessageType::e_QUEUE_OP;
    }
    else {
        D.d_messageType = bmqp::StorageMessageType::e_JOURNAL_OP;
    }

    D.d_flags              = index % 4;
    D.d_pid                = index;
    D.d_journalOffsetWords = index * 100 + 1;

    bsl::string recordBuffer(allocator);
    recordBuffer.resize(k_RECORD_SIZE, index % 256);
    bsl::memcpy(D.d_recordBuffer, recordBuffer.c_str(), k_RECORD_SIZE);

    if (bmqp::StorageMessageType::e_DATA == D.d_messageType ||
        bmqp::StorageMessageType::e_QLIST == D.d_messageType) {
        // Payload's size must be non zero and word aligned
        D.d_payload.resize(4 * (index + 1), 'A');
    }

    dataVec->push_back(D);

    Data& Dref = dataVec->back();

    bsl::shared_ptr<char> journalRecordBufferSp(Dref.d_recordBuffer,
                                                bslstl::SharedPtrNilDeleter(),
                                                allocator);
    bdlbb::BlobBuffer     journalRecordBlobBuffer(journalRecordBufferSp,
                                              k_RECORD_SIZE);

    if (bmqp::StorageMessageType::e_DATA == Dref.d_messageType ||
        bmqp::StorageMessageType::e_QLIST == Dref.d_messageType) {
        bsl::shared_ptr<char> dataBufferSp(
            const_cast<char*>(Dref.d_payload.c_str()),
            bslstl::SharedPtrNilDeleter(),
            allocator);
        bdlbb::BlobBuffer dataBlobBuffer(dataBufferSp,
                                         Dref.d_payload.length());

        return seb->packMessage(D.d_messageType,
                                D.d_pid,
                                D.d_flags,
                                D.d_journalOffsetWords,
                                journalRecordBlobBuffer,
                                dataBlobBuffer);
    }

    return seb->packMessage(D.d_messageType,
                            D.d_pid,
                            D.d_flags,
                            D.d_journalOffsetWords,
                            journalRecordBlobBuffer);
}

/// @brief Build storage events after all threads are ready.
///
/// @param blobSpPool   Pool of blobs shared between the threads.
/// @param numEvents    Number of events to build.
/// @param numMsgs      Number of messages packed in each event.
/// @param startBarrier Barrier to wait on before building.
/// @param doneLatch    Latch to arrive at when done.
static void buildStorageEvents(bmqp::BlobPoolUtil::BlobSpPool* blobSpPool,
                               int                             numEvents,
                               int                             numMsgs,
                               bslmt::Barrier*                 startBarrier,
                               bslmt::Latch*                   doneLatch)
{
    BSLS_ASSERT_OPT(blobSpPool);
    BSLS_ASSERT_OPT(startBarrier);
    BSLS_ASSERT_OPT(doneLatch);

    bslma::Allocator* alloc = &bslma::NewDeleteAllocator::singleton();

    bsl::vector<char>     record(k_RECORD_SIZE, 'x', alloc);
    bsl::shared_ptr<char> recordSp(record.data(),
                                   bslstl::SharedPtrNilDeleter(),
                                   alloc);
    bdlbb::BlobBuffer     recordBuffer(recordSp, k_RECORD_SIZE);

    bmqp::StorageEventBuilder seb(1,  // storage protocol version
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool,
                                  alloc);

    startBarrier->wait();

    for (int i = 0; i < numEvents; ++i) {
        for (int j = 0; j < numMsgs; ++j) {
            const bmqt::EventBuilderResult::Enum rc = seb.packMessage(
                bmqp::StorageMessageType::e_CONFIRM,
                1,  // partitionId
                0,  // flags
                1,  // journalOffsetWords
                recordBuffer);
            BSLS_ASSERT_OPT(rc == bmqt::EventBuilderResult::e_SUCCESS);
        }
        BSLS_ASSERT_OPT(seb.blob()->length() > 0);
        seb.reset();
    }

    doneLatch->arrive();
}

/// @brief Measure how fast storage events are built from many threads.
///
/// @param table      Table to add the result row to.
/// @param numThreads Number of threads building events.
/// @param numEvents  Total number of events, split between the threads.
/// @param numMsgs    Number of messages packed in each event.
static void runStorageEventBenchmark(bmqtst::Table* table,
                                     int            numThreads,
                                     int            numEvents,
                                     int            numMsgs)
{
    BSLS_ASSERT_OPT(table);

    bslma::Allocator* alloc = &bslma::NewDeleteAllocator::singleton();

    bdlbb::PooledBlobBufferFactory   bufferFactory(4096, alloc);
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(&bufferFactory, alloc));

    bdlmt::ThreadPool threadPool(bslmt::ThreadAttributes(),
                                 numThreads,
                                 numThreads,
                                 bsl::numeric_limits<int>::max(),
                                 bmqtst::TestHelperUtil::allocator());
    const int         rc = threadPool.start();
    BSLS_ASSERT_OPT(rc == 0);
    (void)rc;

    const int eventsPerThread = numEvents / numThreads;

    bslmt::Barrier startBarrier(numThreads + 1);
    bslmt::Latch   doneLatch(numThreads);

    for (int i = 0; i < numThreads; ++i) {
        threadPool.enqueueJob(
            bdlf::BindUtil::bindS(bmqtst::TestHelperUtil::allocator(),
                                  &buildStorageEvents,
                                  blobSpPool.get(),
                                  eventsPerThread,
                                  numMsgs,
                                  &startBarrier,
                                  &doneLatch));
    }

    startBarrier.wait();
    const bsls::Types::Int64 startTime = bsls::TimeUtil::getTimer();
    doneLatch.wait();
    const bsls::Types::Int64 elapsed = bsls::TimeUtil::getTimer() - startTime;

    threadPool.stop();

    const bsls::Types::Uint64 totalMsgs = static_cast<bsls::Types::Uint64>(
                                              eventsPerThread) *
                                          numThreads * numMsgs;
    const double numSeconds = static_cast<double>(elapsed) / 1000000000LL;

    table->column("Threads").insertValue(
        static_cast<bsls::Types::Uint64>(numThreads));
    table->column("Msgs/event")
        .insertValue(static_cast<bsls::Types::Uint64>(numMsgs));
    table->column("Messages").insertValue(totalMsgs);
    table->column("Time (ns)")
        .insertValue(static_cast<bsls::Types::Uint64>(elapsed));
    table->column("Per msg (ns)")
        .insertValue(static_cast<bsls::Types::Uint64>(elapsed / totalMsgs));
    table->column("Msgs/s").insertValue(
        static_cast<bsls::Types::Uint64>(totalMsgs / numSeconds));
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
// ------------------------------------------------------------------------
// BREATHING TEST
//
// Concerns:
//   Exercise the basic functionality of the component.
//
// Plan:
//   TODO
//
// Testing:
//   Basic functionality
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    const char*        PAYLOAD         = "abcdefghijklmnopqrstuvwx";
    const unsigned int PAYLOAD_LEN     = bsl::strlen(PAYLOAD);  // 24
    const char*        JOURNAL_REC     = "12345678";
    const unsigned int JOURNAL_REC_LEN = bsl::strlen(JOURNAL_REC);  // 8

    // Note that payload and journal record must be word aligned (per
    // StorageEventBuilder's contract)

    // Create StorageEventBuilder
    bmqp::StorageEventBuilder seb(1,  // storage protocol version
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool.get(),
                                  bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(seb.eventSize(),
                     static_cast<int>(sizeof(bmqp::EventHeader)));
    BMQTST_ASSERT_EQ(seb.messageCount(), 0);

    bsl::shared_ptr<char> journalRecordBufferSp(
        const_cast<char*>(JOURNAL_REC),
        bslstl::SharedPtrNilDeleter(),
        bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer journalRecordBlobBuffer(journalRecordBufferSp,
                                              JOURNAL_REC_LEN);

    bsl::shared_ptr<char> dataBufferSp(const_cast<char*>(PAYLOAD),
                                       bslstl::SharedPtrNilDeleter(),
                                       bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer     dataBlobBuffer(dataBufferSp, PAYLOAD_LEN);

    bmqt::EventBuilderResult::Enum rc = seb.packMessage(
        bmqp::StorageMessageType::e_DATA,
        1,     // partitionId
        1,     // flags
        5000,  // journalOffsetW
        journalRecordBlobBuffer,
        dataBlobBuffer);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(PAYLOAD_LEN, static_cast<unsigned int>(seb.eventSize()));
    BMQTST_ASSERT_EQ(seb.messageCount(), 1);

    // Get blob and use bmqp iterator to test
    // Note that bmqp event and bmqp iterators are lower than bmqp builders,
    // and thus, can be used to test them.
    const bdlbb::Blob& eventBlob = *seb.blob();
    bmqp::Event rawEvent(&eventBlob, bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT(true == rawEvent.isValid());
    BSLS_ASSERT(true == rawEvent.isStorageEvent());

    bmqp::StorageMessageIterator storageIter;
    rawEvent.loadStorageMessageIterator(&storageIter);

    BMQTST_ASSERT_EQ(storageIter.isValid(), true);
    BMQTST_ASSERT_EQ(storageIter.next(), 1);

    BMQTST_ASSERT_EQ(storageIter.header().flags(), 1);
    BMQTST_ASSERT_EQ(storageIter.header().storageProtocolVersion(), 1);
    BMQTST_ASSERT_EQ(storageIter.header().partitionId(), 1U);
    BMQTST_ASSERT_EQ(storageIter.header().journalOffsetWords(), 5000U);
    BMQTST_ASSERT_EQ(storageIter.header().messageType(),
                     bmqp::StorageMessageType::e_DATA);

    bmqu::BlobPosition position;
    BMQTST_ASSERT_EQ(0, storageIter.loadDataPosition(&position));
    int res, compareResult;
    res = bmqu::BlobUtil::compareSection(&compareResult,
                                         eventBlob,
                                         position,
                                         JOURNAL_REC,
                                         JOURNAL_REC_LEN);
    BMQTST_ASSERT_EQ(res, 0);
    BMQTST_ASSERT_EQ(compareResult, 0);

    bmqu::BlobPosition dataPos;
    BMQTST_ASSERT_EQ(0,
                     bmqu::BlobUtil::findOffsetSafe(&dataPos,
                                                    eventBlob,
                                                    position,
                                                    JOURNAL_REC_LEN));

    res = bmqu::BlobUtil::compareSection(&compareResult,
                                         eventBlob,
                                         dataPos,
                                         PAYLOAD,
                                         PAYLOAD_LEN);

    BMQTST_ASSERT_EQ(0, storageIter.next());  // we added only 1 msg
}

static void test2_storageEventHavingMultipleMessages()
// ------------------------------------------------------------------------
// STORAGE EVENT HAVING MULTIPLE MESSAGES
//
// Build an event with multiple STORAGE msgs. Iterate and verify
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("STORAGE EVENT HAVING MULTIPLE"
                                      " MESSAGES");

    const int                      k_SPV = 2;  // Storage protocol version
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));

    bmqp::StorageEventBuilder seb(k_SPV,
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool.get(),
                                  bmqtst::TestHelperUtil::allocator());
    bsl::vector<Data>         data(bmqtst::TestHelperUtil::allocator());
    const size_t              NUM_MSGS = 1000;
    data.reserve(NUM_MSGS);

    for (size_t dataIdx = 0; dataIdx < NUM_MSGS; ++dataIdx) {
        bmqt::EventBuilderResult::Enum rc = appendMessage(
            dataIdx,
            &seb,
            &data,
            bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ_D(dataIdx, rc, bmqt::EventBuilderResult::e_SUCCESS);
    }

    // Iterate and check
    const bdlbb::Blob& eventBlob = *seb.blob();
    bmqp::Event rawEvent(&eventBlob, bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT(true == rawEvent.isValid());
    BSLS_ASSERT(true == rawEvent.isStorageEvent());

    bmqp::StorageMessageIterator iter;
    rawEvent.loadStorageMessageIterator(&iter);
    BMQTST_ASSERT_EQ(iter.isValid(), true);

    size_t dataIndex = 0;

    while (1 == iter.next() && dataIndex < NUM_MSGS) {
        const Data& D = data[dataIndex];

        BMQTST_ASSERT_EQ_D(dataIndex, true, iter.isValid());

        BMQTST_ASSERT_EQ_D(dataIndex,
                           k_SPV,
                           iter.header().storageProtocolVersion());

        BMQTST_ASSERT_EQ_D(dataIndex, D.d_flags, iter.header().flags());
        BMQTST_ASSERT_EQ_D(dataIndex, D.d_pid, iter.header().partitionId());
        BMQTST_ASSERT_EQ_D(dataIndex,
                           D.d_messageType,
                           iter.header().messageType());

        bmqu::BlobPosition recordPosition;
        BMQTST_ASSERT_EQ_D(dataIndex,
                           0,
                           iter.loadDataPosition(&recordPosition));

        int res, compareResult;
        res = bmqu::BlobUtil::compareSection(&compareResult,
                                             eventBlob,
                                             recordPosition,
                                             D.d_recordBuffer,
                                             k_RECORD_SIZE);
        BMQTST_ASSERT_EQ_D(dataIndex, 0, res);
        BMQTST_ASSERT_EQ_D(dataIndex, 0, compareResult);

        if (bmqp::StorageMessageType::e_DATA == D.d_messageType ||
            bmqp::StorageMessageType::e_QLIST == D.d_messageType) {
            bmqu::BlobPosition payloadPos;
            BMQTST_ASSERT_EQ(0,
                             bmqu::BlobUtil::findOffsetSafe(&payloadPos,
                                                            eventBlob,
                                                            recordPosition,
                                                            k_RECORD_SIZE));
            res = bmqu::BlobUtil::compareSection(&compareResult,
                                                 eventBlob,
                                                 payloadPos,
                                                 D.d_payload.c_str(),
                                                 D.d_payload.size());
            BMQTST_ASSERT_EQ_D(dataIndex, 0, res);
            BMQTST_ASSERT_EQ_D(dataIndex, 0, compareResult);
        }

        ++dataIndex;
    }

    BMQTST_ASSERT_EQ(data.size(), dataIndex);
    BMQTST_ASSERT_EQ(iter.isValid(), false);
}

static void test3_packMessage_payloadTooBig()
// ------------------------------------------------------------------------
// PACK MESSAGE - PAYLOAD TOO BIG
//
// Concerns:
//   Test behavior when trying to build *one* big message.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PACK MESSAGE - PAYLOAD TOO BIG");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));

    const int          k_SPV               = 1;  // Storage proto version
    const char*        PAYLOAD             = "abcdefghijklmnopqrstuvwx";
    const unsigned int PAYLOAD_LEN         = bsl::strlen(PAYLOAD);  // 24
    const char*        JOURNAL_REC         = "12345678";
    const unsigned int JOURNAL_REC_LEN     = bsl::strlen(JOURNAL_REC);  // 8
    const char*        IGNORED_JOURNAL_REC = "abcedfgh";                // 8

    bmqp::StorageEventBuilder seb(k_SPV,
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool.get(),
                                  bmqtst::TestHelperUtil::allocator());
    bsl::string               bigPayload(bmqtst::TestHelperUtil::allocator());
    bigPayload.resize(bmqp::StorageHeader::k_MAX_PAYLOAD_SIZE_SOFT + 4, 'a');
    // Note that payload's size must be word aligned.

    bsl::shared_ptr<char> journalRecordBufferSp(
        const_cast<char*>(IGNORED_JOURNAL_REC),
        bslstl::SharedPtrNilDeleter(),
        bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer journalRecordBlobBuffer(
        journalRecordBufferSp,
        bsl::strlen(IGNORED_JOURNAL_REC));

    bsl::shared_ptr<char> dataBufferSp(const_cast<char*>(bigPayload.c_str()),
                                       bslstl::SharedPtrNilDeleter(),
                                       bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer     dataBlobBuffer(dataBufferSp, bigPayload.length());

    bmqt::EventBuilderResult::Enum rc = seb.packMessage(
        bmqp::StorageMessageType::e_DATA,
        1,    // partitionId
        2,    // flags
        450,  // journalOffsetWords
        journalRecordBlobBuffer,
        dataBlobBuffer);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_PAYLOAD_TOO_BIG);
    BMQTST_ASSERT_EQ(seb.eventSize(),
                     static_cast<int>(sizeof(bmqp::EventHeader)));
    BMQTST_ASSERT_EQ(seb.messageCount(), 0);

    journalRecordBufferSp.reset(const_cast<char*>(JOURNAL_REC),
                                bslstl::SharedPtrNilDeleter(),
                                bmqtst::TestHelperUtil::allocator());
    journalRecordBlobBuffer.reset(journalRecordBufferSp, JOURNAL_REC_LEN);

    dataBufferSp.reset(const_cast<char*>(PAYLOAD),
                       bslstl::SharedPtrNilDeleter(),
                       bmqtst::TestHelperUtil::allocator());
    dataBlobBuffer.reset(dataBufferSp, PAYLOAD_LEN);

    // Now append a "regular"-sized message and make sure event builder
    // behaves as expected
    rc = seb.packMessage(bmqp::StorageMessageType::e_DATA,
                         1,    // partitionId
                         2,    // flags
                         290,  // journalOffsetWords
                         journalRecordBlobBuffer,
                         dataBlobBuffer);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader) + sizeof(bmqp::StorageHeader) +
                         JOURNAL_REC_LEN + PAYLOAD_LEN,
                     static_cast<unsigned int>(seb.eventSize()));
    BMQTST_ASSERT_EQ(seb.messageCount(), 1);

    const bdlbb::Blob& eventBlob = *seb.blob();
    bmqp::Event rawEvent(&eventBlob, bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT(true == rawEvent.isValid());
    BSLS_ASSERT(true == rawEvent.isStorageEvent());

    bmqp::StorageMessageIterator storageIter;
    rawEvent.loadStorageMessageIterator(&storageIter);

    BMQTST_ASSERT_EQ(storageIter.isValid(), true);
    BMQTST_ASSERT_EQ(storageIter.next(), 1);

    BMQTST_ASSERT_EQ(storageIter.header().flags(), 2);
    BMQTST_ASSERT_EQ(storageIter.header().storageProtocolVersion(), 1);
    BMQTST_ASSERT_EQ(storageIter.header().partitionId(), 1U);
    BMQTST_ASSERT_EQ(storageIter.header().journalOffsetWords(), 290U);
    BMQTST_ASSERT_EQ(storageIter.header().messageType(),
                     bmqp::StorageMessageType::e_DATA);

    bmqu::BlobPosition position;
    BMQTST_ASSERT_EQ(storageIter.loadDataPosition(&position), 0);
    int res, compareResult;
    res = bmqu::BlobUtil::compareSection(&compareResult,
                                         eventBlob,
                                         position,
                                         JOURNAL_REC,
                                         JOURNAL_REC_LEN);
    BMQTST_ASSERT_EQ(0, res);
    BMQTST_ASSERT_EQ(0, compareResult);

    bmqu::BlobPosition dataPos;
    BMQTST_ASSERT_EQ(0,
                     bmqu::BlobUtil::findOffsetSafe(&dataPos,
                                                    eventBlob,
                                                    position,
                                                    JOURNAL_REC_LEN));

    res = bmqu::BlobUtil::compareSection(&compareResult,
                                         eventBlob,
                                         dataPos,
                                         PAYLOAD,
                                         PAYLOAD_LEN);

    BMQTST_ASSERT_EQ(0, res);
    BMQTST_ASSERT_EQ(false, storageIter.next());  // we added only 1 msg
}

static void test4_packMessageRaw()
// ------------------------------------------------------------------------
// PACK MESSAGE RAW
//
// Concerns:
//   Test behavior when trying to build an event containing multiple
//   messages, all added via 'packMessageRaw'.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PACK MESSAGE RAW");

    // We will build an event (event 'A') contain multiple messages using
    // 'packMessage' which has been tested in case 2.  We will then iterate
    // over this event and create a new event (event 'B') using
    // 'packMessageRaw', leveraging the header position and length of each
    // message. Finally, we will iterate event 'B' and verify it against the
    // messages packed in event 'A'.

    const int                      k_SPV = 2;  // Storage protocol version
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bmqp::StorageEventBuilder sebA(k_SPV,
                                   bmqp::EventType::e_STORAGE,
                                   blobSpPool.get(),
                                   bmqtst::TestHelperUtil::allocator());
    bsl::vector<Data>         data(bmqtst::TestHelperUtil::allocator());
    const size_t              NUM_MSGS = 1000;
    data.reserve(NUM_MSGS);

    for (size_t dataIdx = 0; dataIdx < NUM_MSGS; ++dataIdx) {
        bmqt::EventBuilderResult::Enum rc = appendMessage(
            dataIdx,
            &sebA,
            &data,
            bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ_D(dataIdx, rc, bmqt::EventBuilderResult::e_SUCCESS);
    }

    const bdlbb::Blob& eventA = *sebA.blob();
    bmqp::Event        rawEventA(&eventA, bmqtst::TestHelperUtil::allocator());
    BSLS_ASSERT(rawEventA.isValid() == true);
    BSLS_ASSERT(rawEventA.isStorageEvent() == true);

    bmqp::StorageMessageIterator iterA;
    rawEventA.loadStorageMessageIterator(&iterA);
    BMQTST_ASSERT_EQ(iterA.isValid(), true);

    size_t dataIndex = 0;

    // Iterate over event 'A', and create event 'B' using 'packMessageRaw'.
    bmqp::StorageEventBuilder sebB(k_SPV,
                                   bmqp::EventType::e_STORAGE,
                                   blobSpPool.get(),
                                   bmqtst::TestHelperUtil::allocator());

    while (1 == iterA.next() && dataIndex < NUM_MSGS) {
        BMQTST_ASSERT_EQ_D(dataIndex, true, iterA.isValid());

        const bmqp::StorageHeader& header = iterA.header();

        bmqt::EventBuilderResult::Enum buildRc = sebB.packMessageRaw(
            eventA,
            iterA.headerPosition(),
            header.messageWords() * bmqp::Protocol::k_WORD_SIZE);

        BMQTST_ASSERT_EQ_D(dataIndex,
                           buildRc,
                           bmqt::EventBuilderResult::e_SUCCESS);

        ++dataIndex;
    }

    BMQTST_ASSERT_EQ(data.size(), dataIndex);
    BMQTST_ASSERT_EQ(iterA.isValid(), false);

    // Finally, iterate over event 'B' and verify.
    const bdlbb::Blob& eventB = *sebB.blob();
    bmqp::Event        rawEventB(&eventB, bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT(true == rawEventB.isValid());
    BSLS_ASSERT(true == rawEventB.isStorageEvent());

    bmqp::StorageMessageIterator iterB;
    rawEventB.loadStorageMessageIterator(&iterB);
    BMQTST_ASSERT_EQ(iterB.isValid(), true);

    dataIndex = 0;

    while (1 == iterB.next() && dataIndex < NUM_MSGS) {
        const Data& D = data[dataIndex];

        BMQTST_ASSERT_EQ_D(dataIndex, true, iterB.isValid());
        BMQTST_ASSERT_EQ_D(dataIndex,
                           k_SPV,
                           iterB.header().storageProtocolVersion());

        BMQTST_ASSERT_EQ_D(dataIndex, D.d_flags, iterB.header().flags());
        BMQTST_ASSERT_EQ_D(dataIndex, D.d_pid, iterB.header().partitionId());

        BMQTST_ASSERT_EQ_D(dataIndex,
                           D.d_messageType,
                           iterB.header().messageType());

        bmqu::BlobPosition recordPosition;
        BMQTST_ASSERT_EQ_D(dataIndex,
                           0,
                           iterB.loadDataPosition(&recordPosition));

        int res, compareResult;
        res = bmqu::BlobUtil::compareSection(&compareResult,
                                             eventB,
                                             recordPosition,
                                             D.d_recordBuffer,
                                             k_RECORD_SIZE);
        BMQTST_ASSERT_EQ_D(dataIndex, 0, res);
        BMQTST_ASSERT_EQ_D(dataIndex, 0, compareResult);

        if (bmqp::StorageMessageType::e_DATA == D.d_messageType ||
            bmqp::StorageMessageType::e_QLIST == D.d_messageType) {
            bmqu::BlobPosition payloadPos;
            BMQTST_ASSERT_EQ(0,
                             bmqu::BlobUtil::findOffsetSafe(&payloadPos,
                                                            eventB,
                                                            recordPosition,
                                                            k_RECORD_SIZE));
            res = bmqu::BlobUtil::compareSection(&compareResult,
                                                 eventB,
                                                 payloadPos,
                                                 D.d_payload.c_str(),
                                                 D.d_payload.size());
            BMQTST_ASSERT_EQ_D(dataIndex, 0, res);
            BMQTST_ASSERT_EQ_D(dataIndex, 0, compareResult);
        }

        ++dataIndex;
    }

    BMQTST_ASSERT_EQ(data.size(), dataIndex);
    BMQTST_ASSERT_EQ(iterB.isValid(), false);
}

static void test5_packMessageRaw_emptyMessage()
// ------------------------------------------------------------------------
// PACK MESSAGE RAW - EMPTY MESSAGE
//
// Concerns:
//   1. Test behavior when trying to build an event by packing an empty
//      message using 'packMessageRaw'.
//
// Plan:
//   1. Attempt to pack an empty message and verify success.
//
// Testing:
//   packMessageRaw
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PACK MESSAGE RAW - EMPTY MESSAGE");

    const int                      k_SPV = 2;  // Storage protocol version
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bmqp::StorageEventBuilder seb(k_SPV,
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool.get(),
                                  bmqtst::TestHelperUtil::allocator());

    bdlbb::Blob emptyBlob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    BSLS_ASSERT_OPT(emptyBlob.length() == 0);
    BMQTST_ASSERT_SAFE_FAIL(
        seb.packMessageRaw(emptyBlob, bmqu::BlobPosition(0, 0), 0));
    BMQTST_ASSERT_EQ(
        seb.packMessageRaw(emptyBlob, bmqu::BlobPosition(0, 0), 10),
        bmqt::EventBuilderResult::e_SUCCESS);
    // Above we packMessageRaw with 'length' of 10 because we need an
    // arbitrary 'length > 0' to not trigger an assert and at the same time
    // ensure that packing an empty blob succeeds.
    BMQTST_ASSERT_EQ(bdlbb::BlobUtil::compare(*seb.blob(), emptyBlob), 0);
    BMQTST_ASSERT_EQ(seb.messageCount(), 0);
    BMQTST_ASSERT_EQ(seb.eventSize(),
                     static_cast<int>(sizeof(bmqp::EventHeader)));
}

static void test6_packMessageRaw_invalidPosition()
// ------------------------------------------------------------------------
// PACK MESSAGE RAW - INVALID POSITION
//
// Concerns:
//   1. Test behavior when trying to build an event by packing a message
//      and specifying an invalid start position.
//
// Plan:
//   1. Attempt to pack a message starting at an invalid start position and
//      verify failure.
//
// Testing:
//   packMessageRaw
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PACK MESSAGE RAW - INVALID POSITION");

    const int                      k_SPV = 2;  // Storage protocol version
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bdlbb::Blob               k_EMPTY_BLOB(&bufferFactory,
                             bmqtst::TestHelperUtil::allocator());
    bmqp::StorageEventBuilder seb(k_SPV,
                                  bmqp::EventType::e_STORAGE,
                                  blobSpPool.get(),
                                  bmqtst::TestHelperUtil::allocator());

    // 1.
    bsl::string payloadStr(1024U, 'x', bmqtst::TestHelperUtil::allocator());
    bsl::shared_ptr<char> dataBufferSp(const_cast<char*>(payloadStr.c_str()),
                                       bslstl::SharedPtrNilDeleter(),
                                       bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer     dataBlobBuffer(dataBufferSp, payloadStr.length());

    bdlbb::Blob message(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    message.appendDataBuffer(dataBlobBuffer);

    bmqu::BlobPosition invalidPosition(-1, -1);
    BMQTST_ASSERT_NE(
        seb.packMessageRaw(message, invalidPosition, message.length()),
        bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_EQ(bdlbb::BlobUtil::compare(*seb.blob(), k_EMPTY_BLOB), 0);
    BMQTST_ASSERT_EQ(seb.messageCount(), 0);
    BMQTST_ASSERT_EQ(seb.eventSize(),
                     static_cast<int>(sizeof(bmqp::EventHeader)));
}

static void test7_buildEventMemoryUsage()
// ------------------------------------------------------------------------
// BUILD EVENT MEMORY USAGE
//
// Concerns:
//   The memory held by a built event stays close to the event length,
//   even with many small messages.
//
// Plan:
//   1. Build an event with many small journal records, using one
//      allocator for all the blob buffers.
//   2. Release everything except the event, and check that the memory
//      still in use is not much bigger than the event length.
//   3. Iterate the event and verify every message.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BUILD EVENT MEMORY USAGE");

    const int k_BUFFER_SIZE = 1024;
    const int k_NUM_MSGS    = 100;
    const int k_SPV         = 2;  // Storage protocol version
    const int k_PID         = 3;

    bsl::vector<char>     record(k_RECORD_SIZE,
                             'x',
                             bmqtst::TestHelperUtil::allocator());
    bsl::shared_ptr<char> recordSp(record.data(),
                                   bslstl::SharedPtrNilDeleter(),
                                   bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer     recordBuffer(recordSp, k_RECORD_SIZE);

    bslma::TestAllocator             bufferAllocator("buffers");
    bdlbb::SimpleBlobBufferFactory   bufferFactory(k_BUFFER_SIZE,
                                                 &bufferAllocator);
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));

    bsl::shared_ptr<bdlbb::Blob> event;
    {
        bmqp::StorageEventBuilder seb(k_SPV,
                                      bmqp::EventType::e_STORAGE,
                                      blobSpPool.get(),
                                      bmqtst::TestHelperUtil::allocator());

        for (int i = 0; i < k_NUM_MSGS; ++i) {
            BMQTST_ASSERT_EQ_D(
                i,
                bmqt::EventBuilderResult::e_SUCCESS,
                seb.packMessage(bmqp::StorageMessageType::e_CONFIRM,
                                k_PID,
                                0,  // flags
                                i + 1,
                                recordBuffer));
        }

        event = seb.blob();
    }

    // All the buffer memory still in use is held by the event.
    const bsls::Types::Int64 k_MSG_SIZE = sizeof(bmqp::StorageHeader) +
                                          k_RECORD_SIZE;
    const bsls::Types::Int64 k_REASONABLE_SIZE = k_MSG_SIZE * 2 * k_NUM_MSGS;
    BMQTST_ASSERT_LE(bufferAllocator.numBytesInUse(), k_REASONABLE_SIZE);

    bmqp::Event rawEvent(event.get(), bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT(rawEvent.isStorageEvent());

    bmqp::StorageMessageIterator iter;
    rawEvent.loadStorageMessageIterator(&iter);
    BMQTST_ASSERT(iter.isValid());

    int numMsgs = 0;
    while (iter.next() == 1) {
        BMQTST_ASSERT_EQ_D(numMsgs,
                           static_cast<unsigned int>(k_PID),
                           iter.header().partitionId());
        BMQTST_ASSERT_EQ_D(numMsgs,
                           static_cast<unsigned int>(numMsgs + 1),
                           iter.header().journalOffsetWords());

        bmqu::BlobPosition recordPosition;
        BMQTST_ASSERT_EQ_D(numMsgs, 0, iter.loadDataPosition(&recordPosition));

        int compareResult = 0;
        BMQTST_ASSERT_EQ_D(numMsgs,
                           0,
                           bmqu::BlobUtil::compareSection(&compareResult,
                                                          *event,
                                                          recordPosition,
                                                          record.data(),
                                                          k_RECORD_SIZE));
        BMQTST_ASSERT_EQ_D(numMsgs, 0, compareResult);
        ++numMsgs;
    }

    BMQTST_ASSERT_EQ(k_NUM_MSGS, numMsgs);
}

static void testN1_multithreadBuildBenchmark()
// --------------------------------------------------------------------
// MULTITHREAD BUILD BENCHMARK
//
// Concerns:
//   Check how fast storage events are built from many threads that
//   share one blob buffer factory and one blob pool.
//
// Plan:
//   1. For each number of threads, build a fixed total number of events
//      split between the threads, each thread with its own builder.
//   2. Measure the elapsed time and print the results table.
// --------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("MULTITHREAD BUILD BENCHMARK");

    const int k_NUM_EVENTS = 200 * 1000;

    bmqtst::Table table(bmqtst::TestHelperUtil::allocator());
    runStorageEventBenchmark(&table, 1, k_NUM_EVENTS, 1);
    runStorageEventBenchmark(&table, 2, k_NUM_EVENTS, 1);
    runStorageEventBenchmark(&table, 4, k_NUM_EVENTS, 1);
    runStorageEventBenchmark(&table, 8, k_NUM_EVENTS, 1);
    runStorageEventBenchmark(&table, 1, k_NUM_EVENTS, 32);
    runStorageEventBenchmark(&table, 2, k_NUM_EVENTS, 32);
    runStorageEventBenchmark(&table, 4, k_NUM_EVENTS, 32);
    runStorageEventBenchmark(&table, 8, k_NUM_EVENTS, 32);
    table.print(bsl::cout);
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    // Temporary workaround to suppress the 'unused operator
    // NestedTraitDeclaration' warning/error generated by clang.  TBD: figure
    // out the right way to "fix" this.
    Data dummy(bmqtst::TestHelperUtil::allocator());
    static_cast<void>(
        static_cast<
            bslmf::NestedTraitDeclaration<Data, bslma::UsesBslmaAllocator> >(
            dummy));

    switch (guard.testCase()) {
    case 0:
    case 7: test7_buildEventMemoryUsage(); break;
    case 6: test6_packMessageRaw_invalidPosition(); break;
    case 5: test5_packMessageRaw_emptyMessage(); break;
    case 4: test4_packMessageRaw(); break;
    case 3: test3_packMessage_payloadTooBig(); break;
    case 2: test2_storageEventHavingMultipleMessages(); break;
    case 1: test1_breathingTest(); break;
    case -1: testN1_multithreadBuildBenchmark(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
