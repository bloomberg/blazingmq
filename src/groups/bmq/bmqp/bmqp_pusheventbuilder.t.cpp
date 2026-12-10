// Copyright 2014-2023 Bloomberg Finance L.P.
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

#include <bmqp_pusheventbuilder.h>

// BMQ
#include <bmqp_event.h>
#include <bmqp_messageproperties.h>
#include <bmqp_pushmessageiterator.h>
#include <bmqt_compressionalgorithmtype.h>
#include <bmqt_messageguid.h>

#include <bmqu_blob.h>
#include <bmqu_memoutstream.h>

// BDE
#include <bdlb_guidutil.h>
#include <bdlb_nullablevalue.h>
#include <bdlb_scopeexit.h>
#include <bdlbb_blob.h>
#include <bdlbb_blobutil.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bdlbb_simpleblobbufferfactory.h>
#include <bdlf_bind.h>
#include <bdlmt_threadpool.h>
#include <bsl_cstdlib.h>
#include <bsl_cstring.h>  // for bsl::strlen
#include <bsl_ctime.h>
#include <bsl_fstream.h>
#include <bsl_iostream.h>
#include <bsl_limits.h>
#include <bsl_string_view.h>
#include <bsl_vector.h>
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
#include <bsl_algorithm.h>
#include <bsl_memory.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

struct Data {
    bmqt::MessageGUID                    d_guid;
    int                                  d_qid;
    bmqp::Protocol::SubQueueInfosArray   d_subQueueInfos;
    bdlbb::Blob                          d_payload;
    int                                  d_flags;
    bmqt::CompressionAlgorithmType::Enum d_compressionAlgorithmType;

    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(Data, bslma::UsesBslmaAllocator)

    // CREATORS
    Data(bdlbb::BlobBufferFactory* bufferFactory, bslma::Allocator* allocator);
    Data(const Data& other, bslma::Allocator* allocator);
};

// CREATORS
Data::Data(bdlbb::BlobBufferFactory* bufferFactory,
           bslma::Allocator*         allocator)
: d_qid(-1)
, d_subQueueInfos(allocator)
, d_payload(bufferFactory, allocator)
, d_flags(0)
, d_compressionAlgorithmType(bmqt::CompressionAlgorithmType::e_NONE)
{
    // NOTHING
}

Data::Data(const Data& other, bslma::Allocator* allocator)
: d_guid(other.d_guid)
, d_qid(other.d_qid)
, d_subQueueInfos(other.d_subQueueInfos, allocator)
, d_payload(other.d_payload, allocator)
, d_flags(other.d_flags)
, d_compressionAlgorithmType(other.d_compressionAlgorithmType)
{
    // NOTHING
}

// Create guid from valid hex rep

/// Above hex string represents a valid guid with these values:
/// TS = bdlb::BigEndianUint64::make(12345)
/// IP = 98765
/// ID = 9999
const char HEX_REP[] = "0000000000003039CD8101000000270F";

/// Return a 15-bit random number between the specified `min` and the
/// specified `max`, inclusive.  The behavior is undefined unless `min >= 0`
/// and `max >= min`.
int generateRandomInteger(int min, int max)
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(min >= 0);
    BSLS_ASSERT_OPT(max >= min);

    return min + (bsl::rand() % (max - min + 1));
}

/// Populate the specified `subQueueInfos` with the specified
/// `numSubQueueInfos` number of randomly generated SubQueueInfos. Note that
/// `subQueueInfos` will be cleared.
void generateSubQueueInfos(bmqp::Protocol::SubQueueInfosArray* subQueueInfos,
                           int numSubQueueInfos)
{
    BSLS_ASSERT_SAFE(subQueueInfos);
    BSLS_ASSERT_SAFE(numSubQueueInfos >= 0);

    subQueueInfos->clear();

    for (int i = 0; i < numSubQueueInfos; ++i) {
        const unsigned int subQueueId = generateRandomInteger(0, 120);
        subQueueInfos->push_back(bmqp::SubQueueInfo(subQueueId));
    }

    BSLS_ASSERT_SAFE(subQueueInfos->size() ==
                     static_cast<unsigned int>(numSubQueueInfos));
}

/// Append at least `atLeastLen` bytes to the specified `blob` and populate
/// the specified `payloadLen` with the number of bytes appended.
void populateBlob(bdlbb::Blob* blob, int* payloadLen, int atLeastLen)
{
    const char* FIXED_PAYLOAD = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRS"
                                "TUVWXYZ0123456789abcdefghijklmno";

    const int FIXED_PAYLOAD_LEN = bsl::strlen(FIXED_PAYLOAD);

    int numIters = atLeastLen / FIXED_PAYLOAD_LEN + 1;

    for (int i = 0; i < numIters; ++i) {
        bdlbb::BlobUtil::append(blob, FIXED_PAYLOAD, FIXED_PAYLOAD_LEN);
    }

    *payloadLen = blob->length();
}

bmqt::EventBuilderResult::Enum
appendMessage(size_t                    iteration,
              bmqp::PushEventBuilder*   peb,
              bsl::vector<Data>*        vec,
              bdlbb::BlobBufferFactory* bufferFactory,
              bslma::Allocator*         allocator)
{
    Data data(bufferFactory, allocator);
    data.d_guid.fromHex(HEX_REP);
    data.d_qid                      = iteration;
    data.d_flags                    = 0;
    data.d_compressionAlgorithmType = bmqt::CompressionAlgorithmType::e_NONE;

    // Between [1, 15] SubQueueInfos
    int numSubQueueInfos = generateRandomInteger(1, 15);
    if (iteration % 7 == 0) {
        // Every 7th iteration we force a PushMessage with no SubQueueInfo
        // option
        numSubQueueInfos = 0;
    }

    generateSubQueueInfos(&data.d_subQueueInfos, numSubQueueInfos);

    bmqt::EventBuilderResult::Enum rc = peb->addSubQueueInfosOption(
        data.d_subQueueInfos);
    if (rc != bmqt::EventBuilderResult::e_SUCCESS) {
        return rc;  // RETURN
    }

    bdlbb::Blob       payload(bufferFactory, allocator);
    const int         blobSize = generateRandomInteger(1, 1024);
    const bsl::string str(blobSize, 'x', allocator);
    bdlbb::BlobUtil::append(&payload, str.c_str(), blobSize);

    data.d_payload = payload;

    vec->push_back(data);

    return peb->packMessage(data.d_payload,
                            data.d_qid,
                            data.d_guid,
                            data.d_flags,
                            data.d_compressionAlgorithmType);
}

bool isDefaultSubscription(
    const bmqp::Protocol::SubQueueInfosArray& subQueueInfos)
{
    return subQueueInfos.size() == 1U &&
           (subQueueInfos[0].id() ==
            bmqp::Protocol::k_DEFAULT_SUBSCRIPTION_ID);
}

/// @brief Build push events after all threads are ready.
///
/// @param blobSpPool    Pool of blobs shared between the threads.
/// @param bufferFactory Buffer factory shared between the threads.
/// @param numEvents     Number of events to build.
/// @param numMsgs       Number of messages packed in each event.
/// @param startBarrier  Barrier to wait on before building.
/// @param doneLatch     Latch to arrive at when done.
static void buildPushEvents(bmqp::BlobPoolUtil::BlobSpPool* blobSpPool,
                            bdlbb::BlobBufferFactory*       bufferFactory,
                            int                             numEvents,
                            int                             numMsgs,
                            bslmt::Barrier*                 startBarrier,
                            bslmt::Latch*                   doneLatch)
{
    BSLS_ASSERT_OPT(blobSpPool);
    BSLS_ASSERT_OPT(bufferFactory);
    BSLS_ASSERT_OPT(startBarrier);
    BSLS_ASSERT_OPT(doneLatch);

    const bsl::string_view k_PAYLOAD(
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz");
    bslma::Allocator* alloc = &bslma::NewDeleteAllocator::singleton();

    bdlbb::Blob payload(bufferFactory, alloc);
    bdlbb::BlobUtil::append(&payload,
                            k_PAYLOAD.data(),
                            static_cast<int>(k_PAYLOAD.length()));

    bmqp::PushEventBuilder peb(blobSpPool, alloc);

    startBarrier->wait();

    for (int i = 0; i < numEvents; ++i) {
        for (int j = 0; j < numMsgs; ++j) {
            const bmqt::EventBuilderResult::Enum rc = peb.packMessage(
                payload,
                1,
                bmqt::MessageGUID(),
                0,
                bmqt::CompressionAlgorithmType::e_NONE);
            BSLS_ASSERT_OPT(rc == bmqt::EventBuilderResult::e_SUCCESS);
        }
        BSLS_ASSERT_OPT(peb.blob()->length() > 0);
        peb.reset();
    }

    doneLatch->arrive();
}

/// @brief Measure how fast push events are built from many threads.
///
/// @param table      Table to add the result row to.
/// @param numThreads Number of threads building events.
/// @param numEvents  Total number of events, split between the threads.
/// @param numMsgs    Number of messages packed in each event.
static void runPushEventBenchmark(bmqtst::Table* table,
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
                                  &buildPushEvents,
                                  blobSpPool.get(),
                                  &bufferFactory,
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
//  - Create a PUSH event with non compressed simple payload, an option
//    specifying subQueueIds and iterate over it using PushMessageIterator
//    iterating over the header, payload and verify the same.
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
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(
        bmqtst::TestHelperUtil::allocator());

    const int               queueId = 4321;
    const bmqt::MessageGUID guid;
    const char*             buffer = "abcdefghijklmnopqrstuvwxyz";
    const int               flags  = 0;
    const int               numSubQueueInfos =
        bmqp::Protocol::SubQueueInfosArray::static_size + 4;
    // Use a value for 'numSubQueueInfos' which extends beyond 'static' part of
    // the 'SubQueueInfosArray'.

    bdlbb::Blob payload(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobUtil::append(&payload, buffer, bsl::strlen(buffer));

    BMQTST_ASSERT_EQ(static_cast<unsigned int>(payload.length()),
                     bsl::strlen(buffer));

    // Create PushEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Add SubQueueInfo option
    generateSubQueueInfos(&subQueueInfos, numSubQueueInfos);

    bmqt::EventBuilderResult::Enum rc = peb.addSubQueueInfosOption(
        subQueueInfos);
    BMQTST_ASSERT_EQ(bmqt::EventBuilderResult::e_SUCCESS, rc);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    // 'eventSize()' excludes unpacked messages
    BMQTST_ASSERT_LT(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    // But the option is written to the underlying blob
    const bsls::Types::Uint64 raftIndex = 0x123456789ULL;
    rc                                  = peb.packMessage(payload,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE,
                         bmqp::MessagePropertiesInfo(),
                         raftIndex);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(payload.length(), peb.eventSize());
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and
    // bmqp iterators are lower than bmqp builders, and thus, can be used
    // to test them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);

    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());

    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());
    BMQTST_ASSERT_EQ(bmqt::CompressionAlgorithmType::e_NONE,
                     pushIter.header().compressionAlgorithmType());
    BMQTST_ASSERT_EQ(raftIndex, pushIter.header().raftIndex());
    bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessagePayload(&payloadBlob));

    BMQTST_ASSERT_EQ(payload.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payloadBlob.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payload.length(), payloadBlob.length());

    BMQTST_ASSERT_EQ(0, bdlbb::BlobUtil::compare(payload, payloadBlob));
    BMQTST_ASSERT_EQ(true, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_INFOS) !=
                         optionsView.end());

    bmqp::Protocol::SubQueueInfosArray retrievedSubQueueInfos(
        bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(
        0,
        optionsView.loadSubQueueInfosOption(&retrievedSubQueueInfos));

    BMQTST_ASSERT_EQ(subQueueInfos.size(), retrievedSubQueueInfos.size());
    for (size_t i = 0; i < subQueueInfos.size(); ++i) {
        BMQTST_ASSERT_EQ_D(i, subQueueInfos[i], retrievedSubQueueInfos[i]);
    }

    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test2_buildEventBackwardsCompatibility()
// ------------------------------------------------------------------------
// BACKWARDS COMPATIBILITY
//
// Concerns:
//   Exercise adding SubQueueInfos without packing the rdaCounter.
//
// Plan:
//  - Create a PUSH event with non compressed simple payload, an option
//    specifying subQueueIds (but not packing the rdaCounter) and iterate
//    over it using PushMessageIterator iterating over the header, payload
//    and verify the same.
//
// Testing:
//   Backwards compatibility
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BACKWARDS COMPATIBILITY");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(
        bmqtst::TestHelperUtil::allocator());

    const int               queueId = 4321;
    const bmqt::MessageGUID guid;
    const char*             buffer = "abcdefghijklmnopqrstuvwxyz";
    const int               flags  = 0;
    const int               numSubQueueInfos =
        bmqp::Protocol::SubQueueInfosArray::static_size + 4;
    // Use a value for 'numSubQueueInfos' which extends beyond 'static' part of
    // the 'SubQueueInfosArray'.

    bdlbb::Blob payload(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobUtil::append(&payload, buffer, bsl::strlen(buffer));

    BMQTST_ASSERT_EQ(static_cast<unsigned int>(payload.length()),
                     bsl::strlen(buffer));

    // Create PushEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Add SubQueueInfo option
    generateSubQueueInfos(&subQueueInfos, numSubQueueInfos);

    bmqt::EventBuilderResult::Enum rc =
        peb.addSubQueueInfosOption(subQueueInfos, false);
    BMQTST_ASSERT_EQ(bmqt::EventBuilderResult::e_SUCCESS, rc);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    // 'eventSize()' excludes unpacked messages
    BMQTST_ASSERT_LT(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    // But the option is written to the underlying blob
    rc = peb.packMessage(payload,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(payload.length(), peb.eventSize());
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and
    // bmqp iterators are lower than bmqp builders, and thus, can be used
    // to test them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);

    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());

    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());
    BMQTST_ASSERT_EQ(bmqt::CompressionAlgorithmType::e_NONE,
                     pushIter.header().compressionAlgorithmType());
    bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessagePayload(&payloadBlob));

    BMQTST_ASSERT_EQ(payload.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payloadBlob.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payload.length(), payloadBlob.length());

    BMQTST_ASSERT_EQ(0, bdlbb::BlobUtil::compare(payload, payloadBlob));
    BMQTST_ASSERT_EQ(true, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_IDS_OLD) !=
                         optionsView.end());

    bmqp::Protocol::SubQueueInfosArray retrievedSubQueueInfos(
        bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(
        0,
        optionsView.loadSubQueueInfosOption(&retrievedSubQueueInfos));

    BMQTST_ASSERT_EQ(subQueueInfos.size(), retrievedSubQueueInfos.size());
    for (size_t i = 0; i < subQueueInfos.size(); ++i) {
        BMQTST_ASSERT_EQ_D(i, subQueueInfos[i], retrievedSubQueueInfos[i]);
    }

    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test3_buildEventWithPackedOption()
// ------------------------------------------------------------------------
// PACKED OPTION
//
// Concerns:
//   Exercise adding a packed option, such as having SubQueueInfos for the
//   default subQueueId with an rdaCounter.
//
// Plan:
//  - Create a PUSH event with non compressed simple payload, an option
//    specifying the default subQueueId and some 'rdaCounter' and iterate
//    over it using PushMessageIterator iterating over the header, payload
//    and verify the same.
//
// Testing:
//   Packed Option
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PACKED OPTION");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(
        bmqtst::TestHelperUtil::allocator());

    const int               queueId = 4321;
    const bmqt::MessageGUID guid;
    const char*             buffer = "abcdefghijklmnopqrstuvwxyz";
    const int               flags  = 0;

    bdlbb::Blob payload(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobUtil::append(&payload, buffer, bsl::strlen(buffer));

    BMQTST_ASSERT_EQ(static_cast<unsigned int>(payload.length()),
                     bsl::strlen(buffer));

    // Create PushEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Add SubQueueInfo option
    subQueueInfos.push_back(
        bmqp::SubQueueInfo(bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID));
    subQueueInfos.back().rdaInfo().setCounter(10);

    bmqt::EventBuilderResult::Enum rc = peb.addSubQueueInfosOption(
        subQueueInfos);

    BMQTST_ASSERT_EQ(bmqt::EventBuilderResult::e_SUCCESS, rc);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    // 'eventSize()' excludes unpacked messages
    BMQTST_ASSERT_LT(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    // But the option is written to the underlying blob
    rc = peb.packMessage(payload,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(payload.length(), peb.eventSize());
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and
    // bmqp iterators are lower than bmqp builders, and thus, can be used
    // to test them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);

    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());

    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());
    BMQTST_ASSERT_EQ(bmqt::CompressionAlgorithmType::e_NONE,
                     pushIter.header().compressionAlgorithmType());
    bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessagePayload(&payloadBlob));

    BMQTST_ASSERT_EQ(payload.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payloadBlob.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payload.length(), payloadBlob.length());

    BMQTST_ASSERT_EQ(0, bdlbb::BlobUtil::compare(payload, payloadBlob));
    BMQTST_ASSERT_EQ(true, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_INFOS) !=
                         optionsView.end());

    bmqp::Protocol::SubQueueInfosArray retrievedSubQueueInfos(
        bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(
        0,
        optionsView.loadSubQueueInfosOption(&retrievedSubQueueInfos));

    BMQTST_ASSERT_EQ(subQueueInfos.size(), retrievedSubQueueInfos.size());
    for (size_t i = 0; i < subQueueInfos.size(); ++i) {
        BMQTST_ASSERT_EQ_D(i, subQueueInfos[i], retrievedSubQueueInfos[i]);
    }

    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test4_buildEventWithMultipleMessages()
// --------------------------------------------------------------------
// Build an event with multiple PUSH msgs. Iterate and verify
// --------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BUILD EVENT WITH MULTIPLE MESSAGES");

    // Create PushEventBuilder
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());

    bsl::vector<Data> data(bmqtst::TestHelperUtil::allocator());

    const size_t k_NUM_MSGS = 1000;

    for (size_t dataIdx = 0; dataIdx < k_NUM_MSGS; ++dataIdx) {
        bmqt::EventBuilderResult::Enum rc = appendMessage(
            dataIdx,
            &peb,
            &data,
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator());

        BMQTST_ASSERT_EQ_D(dataIdx, rc, bmqt::EventBuilderResult::e_SUCCESS);
    }

    // Iterate and check
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);
    BMQTST_ASSERT_EQ(true, pushIter.isValid());

    size_t dataIndex = 0;

    while (pushIter.next() && dataIndex < k_NUM_MSGS) {
        const Data& D = data[dataIndex];

        BMQTST_ASSERT_EQ_D(dataIndex, true, pushIter.isValid());
        BMQTST_ASSERT_EQ_D(dataIndex, 0, pushIter.header().flags());
        BMQTST_ASSERT_EQ_D(dataIndex,
                           D.d_guid,
                           pushIter.header().messageGUID());
        BMQTST_ASSERT_EQ_D(dataIndex, D.d_qid, pushIter.header().queueId());

        bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ_D(dataIndex,
                           0,
                           pushIter.loadMessagePayload(&payloadBlob));

        BMQTST_ASSERT_EQ_D(dataIndex,
                           payloadBlob.length(),
                           pushIter.messagePayloadSize());

        BMQTST_ASSERT_EQ_D(dataIndex,
                           0,
                           bdlbb::BlobUtil::compare(payloadBlob, D.d_payload));

        bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
        BMQTST_ASSERT_EQ(true, optionsView.isValid());

        const bool hasSubQueueInfos = D.d_subQueueInfos.size() > 0;
        BMQTST_ASSERT_EQ(
            hasSubQueueInfos,
            optionsView.find(bmqp::OptionType::e_SUB_QUEUE_INFOS) !=
                optionsView.end());
        if (hasSubQueueInfos) {
            bmqp::Protocol::SubQueueInfosArray retrievedSQInfos(
                bmqtst::TestHelperUtil::allocator());
            BMQTST_ASSERT_EQ(
                0,
                optionsView.loadSubQueueInfosOption(&retrievedSQInfos));
            BMQTST_ASSERT_EQ(D.d_subQueueInfos.size(),
                             retrievedSQInfos.size());
            for (size_t i = 0; i < D.d_subQueueInfos.size(); ++i) {
                BMQTST_ASSERT_EQ_D(i,
                                   D.d_subQueueInfos[i],
                                   retrievedSQInfos[i]);
            }
        }
        ++dataIndex;
    }

    BMQTST_ASSERT_EQ(dataIndex, data.size());
    BMQTST_ASSERT_EQ(false, pushIter.isValid());
}

static void test5_buildEventWithPayloadTooBig()
// ------------------------------------------------------------------------
// PAYLOAD TOO BIG TEST
//
// Concerns:
//   Test behavior when trying to build *one* big message with a
//   payload that is larger than the max allowed.
//
// Plan:
//   - Generate a message with a payload that is larger than the max
//     allowed.
//
// Testing:
//   Behavior when trying to add a message with a large payload.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("PAYLOAD TOO BIG");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    const bmqt::MessageGUID            guid;
    bdlbb::Blob                        bigMsgPayload(&bufferFactory,
                              bmqtst::TestHelperUtil::allocator());
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(
        bmqtst::TestHelperUtil::allocator());
    const int queueId    = 4321;
    int numSubQueueInfos = bmqp::Protocol::SubQueueInfosArray::static_size + 4;
    // Use a value for 'numSubQueueInfos' which extends beyond 'static' part of
    // the 'SubQueueInfosArray'.
    int       payloadLen = 0;
    const int flags      = 0;

    populateBlob(&bigMsgPayload,
                 &payloadLen,
                 bmqp::PushHeader::k_MAX_PAYLOAD_SIZE_SOFT + 1);

    BSLS_ASSERT_SAFE(bmqp::PushHeader::k_MAX_PAYLOAD_SIZE_SOFT <
                     bigMsgPayload.length());

    // Create PutEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Add a valid size option
    generateSubQueueInfos(&subQueueInfos, numSubQueueInfos);
    bmqt::EventBuilderResult::Enum rc = peb.addSubQueueInfosOption(
        subQueueInfos);

    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_LT(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    // We expect 'addSubQueueInfosOption' to write directly to the underlying
    // blob
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Append a message with payload that is bigger than the max allowed
    rc = peb.packMessage(bigMsgPayload,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_PAYLOAD_TOO_BIG);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    // Already-written options have to be removed if packing a message
    // fails
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Now append a "regular"-sized message and make sure event builder
    // behaves as expected
    bdlbb::Blob regularPayload(&bufferFactory,
                               bmqtst::TestHelperUtil::allocator());
    const char* regularBuffer = "abcedefghijklmnopqrstuv";

    bdlbb::BlobUtil::append(&regularPayload,
                            regularBuffer,
                            bsl::strlen(regularBuffer));

    rc = peb.packMessage(regularPayload,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(regularPayload.length(), peb.eventSize());
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and
    // bmqp iterators are lower than bmqp builders, and thus, can be used
    // to test them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());
    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());

    bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessagePayload(&payloadBlob));
    BMQTST_ASSERT_EQ(regularPayload.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payloadBlob.length(), pushIter.messagePayloadSize());

    BMQTST_ASSERT_EQ(0, bdlbb::BlobUtil::compare(payloadBlob, regularPayload));
    BMQTST_ASSERT_EQ(false, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_IDS_OLD) ==
                         optionsView.end());
    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test6_buildEventWithImplicitPayload()
// --------------------------------------------------------------------
// Implicit payload test
// --------------------------------------------------------------------
{
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    const bmqt::MessageGUID guid;
    const int               queueId = 4321;
    const int               flags = bmqp::PushHeaderFlags::e_IMPLICIT_PAYLOAD;

    // Create PutEventBuilder
    bmqp::PushEventBuilder         peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());
    bmqt::EventBuilderResult::Enum rc = peb.packMessage(
        queueId,
        guid,
        flags,
        bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_LT(sizeof(bmqp::EventHeader) + sizeof(bmqp::PushHeader),
                     static_cast<unsigned int>(peb.eventSize()));
    // 'BMQTST_ASSERT_LESS' because of 4byte padding, even for empty payload.
    // If that padding is removed, 'BMQTST_ASSERT_LESS' should change to
    // 'BMQTST_ASSERT_EQ'.
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and bmqp
    // iterators are lower than bmqp builders, and thus, can be used to test
    // them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(true, pushIter.isApplicationDataImplicit());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());
    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());

    bdlbb::Blob dummy(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(false, 0 == pushIter.loadMessagePayload(&dummy));
    BMQTST_ASSERT_EQ(0, pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(false, 0 == pushIter.loadApplicationData(&dummy));
    BMQTST_ASSERT_EQ(0, pushIter.applicationDataSize());
    BMQTST_ASSERT_EQ(false, pushIter.hasMessageProperties());
    BMQTST_ASSERT_EQ(0, pushIter.messagePropertiesSize());
    BMQTST_ASSERT_EQ(false, 0 == pushIter.loadMessageProperties(&dummy));
    BMQTST_ASSERT_EQ(false, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_IDS_OLD) ==
                         optionsView.end());
    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test7_buildEventOptionTooBig()
// ------------------------------------------------------------------------
// OPTION TOO BIG
//
// Concerns:
//   Behavior when trying to build a message with *one* big option.
//
// Plan:
//   - Generate an option with size greater than
//     'bmqp::OptionHeader::k_MAX_SIZE' (8MB at time of writing) and
//     verify failure to add option
//   - Generate an option of valid size and a payload of valid size and
//     verify that PushEventBuilder behaves correctly.
//
// Testing:
//   Behavior of adding an option that is larger than the max allowed.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("OPTION TOO BIG TEST");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    int                                numSubQueueInfos;
    int                                optionSize;
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(
        bmqtst::TestHelperUtil::allocator());

    // No. of SubQueueInfos is exactly one more than would exceed the option
    // size limit.
    numSubQueueInfos = (bmqp::OptionHeader::k_MAX_SIZE -
                        sizeof(bmqp::OptionHeader)) /
                       bmqp::Protocol::k_WORD_SIZE;
    numSubQueueInfos += 1;

    optionSize = sizeof(bmqp::OptionHeader) +
                 numSubQueueInfos * bmqp::Protocol::k_WORD_SIZE;

    BSLS_ASSERT_SAFE(optionSize > bmqp::OptionHeader::k_MAX_SIZE);

    generateSubQueueInfos(&subQueueInfos, numSubQueueInfos);

    // Create PutEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());

    // Add option larger than maximum allowed
    bmqt::EventBuilderResult::Enum rc = peb.addSubQueueInfosOption(
        subQueueInfos);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_OPTION_TOO_BIG);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.blob()->length()));
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Add option of valid size
    numSubQueueInfos = 1;

    generateSubQueueInfos(&subQueueInfos, numSubQueueInfos);
    if (isDefaultSubscription(subQueueInfos)) {
        optionSize = sizeof(bmqp::OptionHeader);
    }
    else {
        optionSize = sizeof(bmqp::OptionHeader) +
                     numSubQueueInfos * bmqp::Protocol::k_WORD_SIZE;
    }

    BSLS_ASSERT_SAFE(optionSize <= bmqp::OptionHeader::k_MAX_SIZE);

    rc = peb.addSubQueueInfosOption(subQueueInfos);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    BMQTST_ASSERT_EQ(sizeof(bmqp::EventHeader),
                     static_cast<size_t>(peb.eventSize()));
    BMQTST_ASSERT_LE(sizeof(bmqp::EventHeader) + sizeof(bmqp::PushHeader) +
                         optionSize,
                     static_cast<size_t>(peb.blob()->length()));
    // Less than or equal due to possible padding
    BMQTST_ASSERT_EQ(0, peb.messageCount());

    // Now append a valid-sized message and make sure event builder behaves as
    // expected
    bdlbb::Blob             regularPayload(&bufferFactory,
                               bmqtst::TestHelperUtil::allocator());
    const char*             regularBuffer = "abcedefghijklmnopqrstuv";
    const int               queueId       = 1399;
    const bmqt::MessageGUID guid;
    const int               flags = 0;

    bdlbb::BlobUtil::append(&regularPayload,
                            regularBuffer,
                            bsl::strlen(regularBuffer));

    bmqp::PushHeader ph;
    ph.setFlags(flags).setQueueId(queueId).setMessageGUID(guid);

    rc = peb.packMessage(regularPayload, ph);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);

    int evtSizeUnpadded = sizeof(bmqp::EventHeader) +
                          sizeof(bmqp::PushHeader) + optionSize +
                          regularPayload.length();
    BMQTST_ASSERT_LE(evtSizeUnpadded, peb.eventSize());
    // Less than or equal due to possible padding
    BMQTST_ASSERT_LE(evtSizeUnpadded, peb.blob()->length());
    // Less than or equal due to possible padding
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Get blob and use bmqp iterator to test.  Note that bmqp event and bmqp
    // iterators are lower than bmqp builders, and thus, can be used to test
    // them.
    bmqp::Event rawEvent(peb.blob().get(),
                         bmqtst::TestHelperUtil::allocator());

    BSLS_ASSERT_SAFE(true == rawEvent.isValid());
    BSLS_ASSERT_SAFE(true == rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(flags, pushIter.header().flags());
    BMQTST_ASSERT_EQ(queueId, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(guid, pushIter.header().messageGUID());

    bdlbb::Blob payloadBlob(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessagePayload(&payloadBlob));
    BMQTST_ASSERT_EQ(regularPayload.length(), pushIter.messagePayloadSize());
    BMQTST_ASSERT_EQ(payloadBlob.length(), pushIter.messagePayloadSize());

    BMQTST_ASSERT_EQ(0, bdlbb::BlobUtil::compare(payloadBlob, regularPayload));
    BMQTST_ASSERT_EQ(true, pushIter.hasOptions());

    bmqp::OptionsView optionsView(bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0, pushIter.loadOptionsView(&optionsView));
    BMQTST_ASSERT_EQ(true, optionsView.isValid());
    BMQTST_ASSERT_EQ(true,
                     optionsView.find(bmqp::OptionType::e_SUB_QUEUE_INFOS) !=
                         optionsView.end());

    bmqp::Protocol::SubQueueInfosArray retrievedSQInfos(
        bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(0,
                     optionsView.loadSubQueueInfosOption(&retrievedSQInfos));
    BMQTST_ASSERT_EQ(subQueueInfos.size(), retrievedSQInfos.size());
    for (size_t i = 0; i < subQueueInfos.size(); ++i) {
        BMQTST_ASSERT_EQ_D(i, subQueueInfos[i], retrievedSQInfos[i]);
    }

    BMQTST_ASSERT_NE(1, pushIter.next());  // we added only 1 msg
}

static void test8_buildEventTooBig()
// ------------------------------------------------------------------------
// // EVENT TOO BIG
//
// Concerns:
//   Behavior when trying to build an event with multiple msgs that
//   together would constitute an event with a size that is larger
//   than the enforced maximum.
//
// Plan:
//   - Generate a valid size message.
//   - Generate another message such that adding this message must fail
//     due to event size exceeding the maximum size allowed.
//
// Testing:
//   Behavior of adding adding multiple messages that together would
//   constitute an event with a size that is larger than the enforced
//   maximum.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("EVENT TOO BIG");

    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    const bmqt::MessageGUID guid;
    bdlbb::Blob             validPayload1(&bufferFactory,
                              bmqtst::TestHelperUtil::allocator());
    const int               queueId  = 4321;
    int                     validLen = 0;
    const int               flags    = 0;

    validLen = bmqp::PushHeader::k_MAX_PAYLOAD_SIZE_SOFT -
               sizeof(bmqp::EventHeader) - sizeof(bmqp::PushHeader) -
               bmqp::Protocol::k_WORD_SIZE;  // max padding

    bsl::string s(validLen, 'x', bmqtst::TestHelperUtil::allocator());

    bdlbb::BlobUtil::append(&validPayload1, s.c_str(), validLen);

    // Create PutEventBuilder
    bmqp::PushEventBuilder peb(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());

    // Add message with valid payload size
    bmqt::EventBuilderResult::Enum rc = peb.packMessage(
        validPayload1,
        queueId,
        guid,
        flags,
        bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
    int evtSize = peb.eventSize();
    BMQTST_ASSERT_LT(validPayload1.length(), evtSize);
    BMQTST_ASSERT_EQ(1, peb.messageCount());

    // Add message with valid payload size such that it would make the event
    // have a size that is larger than the enforced maximum.
    bdlbb::Blob validPayload2(&bufferFactory,
                              bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobUtil::append(&validPayload2, s.c_str(), validLen);

    int count = 1;
    while ((evtSize + sizeof(bmqp::PushHeader) + validLen) <
           bmqp::EventHeader::k_MAX_SIZE_SOFT) {
        rc = peb.packMessage(validPayload2,
                             queueId,
                             guid,
                             flags,
                             bmqt::CompressionAlgorithmType::e_NONE);
        BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_SUCCESS);
        evtSize += sizeof(bmqp::PushHeader) + validLen;
        ++count;
    }
    evtSize = peb.eventSize();  // not calculating padding
    rc      = peb.packMessage(validPayload2,
                         queueId,
                         guid,
                         flags,
                         bmqt::CompressionAlgorithmType::e_NONE);

    BMQTST_ASSERT_EQ(rc, bmqt::EventBuilderResult::e_EVENT_TOO_BIG);
    BMQTST_ASSERT_EQ(evtSize, peb.eventSize());
    BMQTST_ASSERT_EQ(count, peb.messageCount());
}

static void test9_buildEventMemoryUsage()
// --------------------------------------------------------------------
// BUILD EVENT MEMORY USAGE
//
// Concerns:
//   The memory held by a built event stays close to the event length,
//   even with many small messages.
//
// Plan:
//   1. Build an event with many messages with small payloads, using one
//      allocator for all the blob buffers.
//   2. Release everything except the event, and check that the memory
//      still in use is not much bigger than the event length.
//   3. Iterate the event and verify every message.
// --------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BUILD EVENT MEMORY USAGE");

    const int              k_BUFFER_SIZE = 1024;
    const int              k_NUM_MSGS    = 100;
    const int              k_QID         = 5;
    const bsl::string_view k_PAYLOAD     = "abcdefghij";

    bslma::TestAllocator             bufferAllocator("buffers");
    bdlbb::SimpleBlobBufferFactory   bufferFactory(k_BUFFER_SIZE,
                                                 &bufferAllocator);
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));

    bsl::shared_ptr<bdlbb::Blob> event;
    {
        bmqp::PushEventBuilder peb(blobSpPool.get(),
                                   bmqtst::TestHelperUtil::allocator());

        bdlbb::Blob payload(&bufferFactory,
                            bmqtst::TestHelperUtil::allocator());
        bdlbb::BlobUtil::append(&payload,
                                k_PAYLOAD.data(),
                                static_cast<int>(k_PAYLOAD.length()));

        for (int i = 0; i < k_NUM_MSGS; ++i) {
            BMQTST_ASSERT_EQ_D(
                i,
                bmqt::EventBuilderResult::e_SUCCESS,
                peb.packMessage(payload,
                                k_QID,
                                bmqt::MessageGUID(),
                                0,
                                bmqt::CompressionAlgorithmType::e_NONE));
        }

        event = peb.blob();
    }

    // All the buffer memory still in use is held by the event.
    const bsls::Types::Int64 k_REASONABLE_SIZE = 2 * k_NUM_MSGS *
                                                 (sizeof(bmqp::PushHeader) +
                                                  k_PAYLOAD.length());
    BMQTST_ASSERT_LE(bufferAllocator.numBytesInUse(), k_REASONABLE_SIZE);

    bdlbb::PooledBlobBufferFactory otherFactory(
        k_BUFFER_SIZE,
        bmqtst::TestHelperUtil::allocator());
    bdlbb::Blob expectedPayload(&otherFactory,
                                bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobUtil::append(&expectedPayload,
                            k_PAYLOAD.data(),
                            static_cast<int>(k_PAYLOAD.length()));

    bmqp::Event rawEvent(event.get(), bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT(rawEvent.isPushEvent());

    bmqp::PushMessageIterator pushIter(&otherFactory,
                                       bmqtst::TestHelperUtil::allocator());
    rawEvent.loadPushMessageIterator(&pushIter, true);
    BMQTST_ASSERT(pushIter.isValid());

    int numMsgs = 0;
    while (pushIter.next() == 1) {
        BMQTST_ASSERT_EQ_D(numMsgs, k_QID, pushIter.header().queueId());

        bdlbb::Blob msgPayload(bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ_D(numMsgs,
                           0,
                           pushIter.loadMessagePayload(&msgPayload));
        BMQTST_ASSERT_EQ_D(numMsgs,
                           0,
                           bdlbb::BlobUtil::compare(msgPayload,
                                                    expectedPayload));
        ++numMsgs;
    }

    BMQTST_ASSERT_EQ(k_NUM_MSGS, numMsgs);
}

static void testN1_decodeFromFile()
// --------------------------------------------------------------------
// DECODE FROM FILE
//
// Concerns:
//   bmqp::PushEventBuilder encodes bmqp::Event so that binary data
//   can be stored into a file and then restored and decoded back.
//
// Plan:
//   1. Using bmqp::PushEventBuilder encode bmqp::EventType::e_PUSH event.
//   2. Store binary representation of this event into a file.
//   3. Read this file, decode event and verify that it contains a message
//      with expected properties and payload.
// --------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("DECODE FROM FILE");

    const char  k_VALID_HEX_REP[] = "ABCDEF0123456789ABCDEF0123456789";
    const char* k_PAYLOAD         = "abcdefghijklmnopqrstuvwxyz";
    const int   k_PAYLOAD_LEN     = bsl::strlen(k_PAYLOAD);
    const int   k_QID             = 9876;
    const int   k_SIZE            = 128;
    char        buf[k_SIZE]       = {0};
    bdlbb::PooledBlobBufferFactory bufferFactory(
        1024,
        bmqtst::TestHelperUtil::allocator());
    bmqp::BlobPoolUtil::BlobSpPoolSp blobSpPool(
        bmqp::BlobPoolUtil::createBlobPool(
            &bufferFactory,
            bmqtst::TestHelperUtil::allocator()));
    bdlbb::Blob outBlob(&bufferFactory, bmqtst::TestHelperUtil::allocator());
    bdlbb::Blob payloadBlob(&bufferFactory,
                            bmqtst::TestHelperUtil::allocator());
    bmqu::MemOutStream        os(bmqtst::TestHelperUtil::allocator());
    bmqp::PushMessageIterator pushIter(&bufferFactory,
                                       bmqtst::TestHelperUtil::allocator());
    bmqt::MessageGUID         messageGUID;
    bdlb::Guid                guid;

    messageGUID.fromHex(k_VALID_HEX_REP);
    bdlbb::BlobUtil::append(&payloadBlob, k_PAYLOAD, k_PAYLOAD_LEN);

    // Create PutEventBuilder
    bmqp::PushEventBuilder obj(blobSpPool.get(),
                               bmqtst::TestHelperUtil::allocator());

    // Pack one msg
    obj.packMessage(payloadBlob,
                    k_QID,
                    messageGUID,
                    0,
                    bmqt::CompressionAlgorithmType::e_NONE);
    guid = bdlb::GuidUtil::generate();

    os << "msg_push_" << guid << ".bin" << bsl::ends;

    /// Functor invoked to delete the file at the specified `filePath`
    struct local {
        static void deleteFile(const char* filePath)
        {
            BSLS_ASSERT_OPT(bsl::remove(filePath) == 0);
        }
    };

    bdlb::ScopeExitAny guard(
        bdlf::BindUtil::bind(local::deleteFile, os.str().data()));

    // Dump blob into file
    bsl::ofstream ofile(os.str().data(), bsl::ios_base::binary);

    BSLS_ASSERT(ofile.good() == true);

    bdlbb::BlobUtil::copy(buf, *obj.blob(), 0, obj.blob()->length());
    ofile.write(buf, k_SIZE);
    ofile.close();
    bsl::memset(buf, 0, k_SIZE);

    // Read blob from file
    bsl::ifstream ifile(os.str().data(), bsl::ios_base::binary);

    BSLS_ASSERT(ifile.good() == true);

    ifile.read(buf, k_SIZE);
    ifile.close();

    bsl::shared_ptr<char> dataBufferSp(buf,
                                       bslstl::SharedPtrNilDeleter(),
                                       bmqtst::TestHelperUtil::allocator());
    bdlbb::BlobBuffer     dataBlobBuffer(dataBufferSp, k_SIZE);

    outBlob.appendDataBuffer(dataBlobBuffer);
    outBlob.setLength(obj.blob()->length());

    BMQTST_ASSERT_EQ(bdlbb::BlobUtil::compare(*obj.blob(), outBlob), 0);

    // Decode event
    bmqp::Event rawEvent(&outBlob, bmqtst::TestHelperUtil::allocator());

    BMQTST_ASSERT_EQ(rawEvent.isPushEvent(), true);

    rawEvent.loadPushMessageIterator(&pushIter, true);

    BMQTST_ASSERT_EQ(1, pushIter.next());
    BMQTST_ASSERT_EQ(k_QID, pushIter.header().queueId());
    BMQTST_ASSERT_EQ(messageGUID,
                     pushIter.header().messageGUID());  // k_VALID_HEX_REP

    BMQTST_ASSERT_EQ(pushIter.loadMessagePayload(&payloadBlob), 0);
    BMQTST_ASSERT_EQ(pushIter.messagePayloadSize(), k_PAYLOAD_LEN);

    bmqp::MessageProperties prop(bmqtst::TestHelperUtil::allocator());
    int                     res, compareResult;
    res = bmqu::BlobUtil::compareSection(&compareResult,
                                         payloadBlob,
                                         bmqu::BlobPosition(),
                                         k_PAYLOAD,
                                         k_PAYLOAD_LEN);
    BMQTST_ASSERT_EQ(0, res);
    BMQTST_ASSERT_EQ(0, compareResult);
    BMQTST_ASSERT_EQ(false, pushIter.hasMessageProperties());
    BMQTST_ASSERT_EQ(0, pushIter.loadMessageProperties(&prop));
    BMQTST_ASSERT_EQ(0, prop.numProperties());
    BMQTST_ASSERT_EQ(true, pushIter.isValid());
    BMQTST_ASSERT_EQ(0, pushIter.next());  // we added only 1 msg
    BMQTST_ASSERT_EQ(false, pushIter.isValid());
}

static void testN2_multithreadBuildBenchmark()
// --------------------------------------------------------------------
// MULTITHREAD BUILD BENCHMARK
//
// Concerns:
//   Check how fast push events are built from many threads that share
//   one blob buffer factory and one blob pool.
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
    runPushEventBenchmark(&table, 1, k_NUM_EVENTS, 1);
    runPushEventBenchmark(&table, 2, k_NUM_EVENTS, 1);
    runPushEventBenchmark(&table, 4, k_NUM_EVENTS, 1);
    runPushEventBenchmark(&table, 8, k_NUM_EVENTS, 1);
    runPushEventBenchmark(&table, 1, k_NUM_EVENTS, 32);
    runPushEventBenchmark(&table, 2, k_NUM_EVENTS, 32);
    runPushEventBenchmark(&table, 4, k_NUM_EVENTS, 32);
    runPushEventBenchmark(&table, 8, k_NUM_EVENTS, 32);
    table.print(bsl::cout);
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    // Temporary workaround to suppress the 'unused operator
    // NestedTraitDeclaration' warning/error generated by clang.  TBD:
    // figure out the right way to "fix" this.
    Data dummy(static_cast<bdlbb::BlobBufferFactory*>(0),
               bmqtst::TestHelperUtil::allocator());
    static_cast<void>(
        static_cast<
            bslmf::NestedTraitDeclaration<Data, bslma::UsesBslmaAllocator> >(
            dummy));

    unsigned int seed = bsl::time(NULL);
    bsl::srand(seed);
    PV("Seed: " << seed);

    // TODO_POISON_PILL Test new addSubQueueInfosOption() once it starts
    //                  encoding RDA counters.
    switch (guard.testCase()) {
    case 0:
    case 9: test9_buildEventMemoryUsage(); break;
    case 8: test8_buildEventTooBig(); break;
    case 7: test7_buildEventOptionTooBig(); break;
    case 6: test6_buildEventWithImplicitPayload(); break;
    case 5: test5_buildEventWithPayloadTooBig(); break;
    case 4: test4_buildEventWithMultipleMessages(); break;
    case 3: test3_buildEventWithPackedOption(); break;
    case 2: test2_buildEventBackwardsCompatibility(); break;
    case 1: test1_breathingTest(); break;
    case -1: testN1_decodeFromFile(); break;
    case -2: testN2_multithreadBuildBenchmark(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
