// Copyright 2026 Bloomberg Finance L.P.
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

#include <mqbnet_channelitem.h>

// BMQ
#include <bmqp_messageguidgenerator.h>
#include <bmqp_protocol.h>
#include <bmqt_messageguid.h>
#include <bmqu_atomicstate.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bdlma_concurrentpool.h>
#include <bsl_iostream.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bslma_defaultallocatorguard.h>
#include <bslma_managedptr.h>
#include <bslma_newdeleteallocator.h>
#include <bsls_blockgrowth.h>
#include <bsls_keyword.h>
#include <bsls_stopwatch.h>
#include <bsls_types.h>

// TEST DRIVER
#include <bmqtst_table.h>
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------

namespace {

const int k_BUFFER_SIZE = 256;
const int k_QUEUE_ID    = 7;
const int k_SUBQUEUE_ID = 9;

const int k_BATCH_SIZE  = 1000;
const int k_NUM_BATCHES = 1000;

/// Return a blob of the specified `size` bytes, using the specified
/// `bufferFactory` and `allocator`.
bsl::shared_ptr<bdlbb::Blob> makeBlob(bdlbb::BlobBufferFactory* bufferFactory,
                                      int                       size,
                                      bslma::Allocator*         allocator)
{
    bsl::shared_ptr<bdlbb::Blob> blob_sp;
    blob_sp.createInplace(allocator, bufferFactory, allocator);
    blob_sp->setLength(size);

    return blob_sp;
}

/// Return the subscriptions to use in the tests, using the specified
/// `allocator`.
bmqp::Protocol::SubQueueInfosArray
makeSubQueueInfos(bslma::Allocator* allocator)
{
    bmqp::Protocol::SubQueueInfosArray subQueueInfos(allocator);
    subQueueInfos.push_back(bmqp::SubQueueInfo(1));
    subQueueInfos.push_back(bmqp::SubQueueInfo(2));

    return subQueueInfos;
}

/// Arguments to create items of every type.
struct ItemInputs {
    bmqp::PutHeader                    d_putHeader;
    bsl::shared_ptr<const bdlbb::Blob> d_data_sp;
    bsl::shared_ptr<bmqu::AtomicState> d_state_sp;
    bmqp::Protocol::SubQueueInfosArray d_subQueueInfos;
    bmqt::MessageGUID                  d_guid;
    bslma::Allocator*                  d_allocator_p;

    /// @brief Create inputs holding the specified `data`.
    ///
    /// @param data      Payload of the items.
    /// @param allocator Allocator to supply memory to the items.
    ItemInputs(const bsl::shared_ptr<const bdlbb::Blob>& data,
               bslma::Allocator*                         allocator)
    : d_putHeader()
    , d_data_sp(data)
    , d_state_sp()
    , d_subQueueInfos(makeSubQueueInfos(allocator))
    , d_guid(bmqp::MessageGUIDGenerator::testGUID())
    , d_allocator_p(allocator)
    {
        // NOTHING
    }
};

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelPutItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelPutItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelPutItem>(
        new (*pool) mqbnet::ChannelPutItem(inputs.d_putHeader,
                                           inputs.d_data_sp,
                                           inputs.d_state_sp),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelExplicitPayloadPushItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelExplicitPayloadPushItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelExplicitPayloadPushItem>(
        new (*pool) mqbnet::ChannelExplicitPayloadPushItem(
            k_QUEUE_ID,
            inputs.d_guid,
            0,
            bmqt::CompressionAlgorithmType::e_NONE,
            bmqp::MessagePropertiesInfo(),
            inputs.d_data_sp,
            inputs.d_subQueueInfos,
            inputs.d_allocator_p),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelImplicitPayloadPushItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelImplicitPayloadPushItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelImplicitPayloadPushItem>(
        new (*pool) mqbnet::ChannelImplicitPayloadPushItem(
            k_QUEUE_ID,
            inputs.d_guid,
            0,
            bmqt::CompressionAlgorithmType::e_NONE,
            bmqp::MessagePropertiesInfo(),
            inputs.d_subQueueInfos,
            inputs.d_allocator_p),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelAckItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelAckItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelAckItem>(
        new (*pool) mqbnet::ChannelAckItem(0, 0, inputs.d_guid, k_QUEUE_ID),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelConfirmItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelConfirmItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelConfirmItem>(
        new (*pool) mqbnet::ChannelConfirmItem(k_QUEUE_ID,
                                               k_SUBQUEUE_ID,
                                               inputs.d_guid),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelRejectItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelRejectItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelRejectItem>(
        new (*pool) mqbnet::ChannelRejectItem(k_QUEUE_ID,
                                              k_SUBQUEUE_ID,
                                              inputs.d_guid),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
/// @param inputs Arguments to create the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelBlobItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&      inputs,
           mqbnet::ChannelBlobItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelBlobItem>(
        new (*pool) mqbnet::ChannelBlobItem(inputs.d_data_sp,
                                            bmqp::EventType::e_CONTROL,
                                            inputs.d_state_sp),
        pool);
}

/// @brief Create an item of the type given by the tag.
///
/// @param pool   Pool to supply memory to the item.
///
/// @return The item, returning its memory to `pool` when destroyed.
bslma::ManagedPtr<mqbnet::ChannelWakeUpItem>
createItem(bdlma::ConcurrentPool* pool,
           const ItemInputs&,
           mqbnet::ChannelWakeUpItem*)
{
    return bslma::ManagedPtr<mqbnet::ChannelWakeUpItem>(
        new (*pool) mqbnet::ChannelWakeUpItem(),
        pool);
}

/// @brief Functor creating and destroying batches of `ITEM` objects from its
///        own pool.
template <class ITEM>
class CreateBatch {
  private:
    // DATA
    const ItemInputs*       d_inputs_p;
    bdlma::ConcurrentPool   d_pool;
    bslma::ManagedPtr<ITEM> d_items[k_BATCH_SIZE];

    // NOT IMPLEMENTED
    CreateBatch(const CreateBatch&) BSLS_KEYWORD_DELETED;
    CreateBatch& operator=(const CreateBatch&) BSLS_KEYWORD_DELETED;

  public:
    /// @brief Create a functor with an empty pool.
    ///
    /// @param inputs Arguments to create the items.
    explicit CreateBatch(const ItemInputs* inputs)
    : d_inputs_p(inputs)
    , d_pool(sizeof(ITEM),
             bsls::BlockGrowth::BSLS_CONSTANT,
             inputs->d_allocator_p)
    , d_items()
    {
        // PRECONDITIONS
        BSLS_ASSERT_OPT(d_inputs_p);
    }

    /// @brief Create and destroy one batch of items.
    void operator()()
    {
        for (int i = 0; i < k_BATCH_SIZE; ++i) {
            d_items[i] = createItem(&d_pool,
                                    *d_inputs_p,
                                    static_cast<ITEM*>(0));
        }
        for (int i = 0; i < k_BATCH_SIZE; ++i) {
            d_items[i].reset();
        }
    }
};

/// @brief Add a row with the size and the creation time of `ITEM`.
///
/// @param[out] results Table to add the row to.
/// @param      name    Name of the item type.
/// @param      inputs  Arguments to create the items.
template <class ITEM>
void benchmarkCreation(bmqtst::Table*    results,
                       bsl::string_view  name,
                       const ItemInputs& inputs)
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(results);

    CreateBatch<ITEM> createBatch(&inputs);
    createBatch();

    bsls::Stopwatch stopwatch;
    stopwatch.start();
    for (int i = 0; i < k_NUM_BATCHES; ++i) {
        createBatch();
    }
    stopwatch.stop();

    results->column("Item").insertValue(name);
    results->column("sizeof").insertValue(
        static_cast<bsls::Types::Uint64>(sizeof(ITEM)));
    results->column("Construction, ns")
        .insertValue(bsl::to_string(stopwatch.elapsedTime() * 1e9 /
                                    (k_NUM_BATCHES * k_BATCH_SIZE)));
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
//   Each item reports its own type, event type and fields, and is recovered
//   from the base class by 'the'.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    bdlbb::PooledBlobBufferFactory bufferFactory(k_BUFFER_SIZE, alloc);

    const bsl::shared_ptr<const bdlbb::Blob> data_sp = makeBlob(&bufferFactory,
                                                                k_BUFFER_SIZE,
                                                                alloc);
    const bmqt::MessageGUID guid = bmqp::MessageGUIDGenerator::testGUID();
    const bsl::shared_ptr<bmqu::AtomicState> state_sp;

    {
        PVV("PUT");

        bmqp::PutHeader putHeader;
        putHeader.setQueueId(k_QUEUE_ID).setMessageGUID(guid);

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelPutItem>(
                alloc,
                putHeader,
                data_sp,
                state_sp));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_PUT);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_PUT);

        const mqbnet::ChannelPutItem* put =
            item->the<mqbnet::ChannelPutItem>();
        BMQTST_ASSERT_EQ(put->putHeader().queueId(), k_QUEUE_ID);
        BMQTST_ASSERT_EQ(put->data(), data_sp);
    }

    {
        PVV("PUSH with payload");

        const bmqp::Protocol::SubQueueInfosArray subQueueInfos =
            makeSubQueueInfos(alloc);

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<
                mqbnet::ChannelExplicitPayloadPushItem>(
                alloc,
                k_QUEUE_ID,
                guid,
                0,
                bmqt::CompressionAlgorithmType::e_NONE,
                bmqp::MessagePropertiesInfo(),
                data_sp,
                subQueueInfos,
                alloc));

        BMQTST_ASSERT_EQ(item->type(),
                         mqbnet::ChannelItemType::e_EXPLICIT_PAYLOAD_PUSH);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_PUSH);

        const mqbnet::ChannelExplicitPayloadPushItem* push =
            item->the<mqbnet::ChannelExplicitPayloadPushItem>();
        BMQTST_ASSERT_EQ(push->queueId(), k_QUEUE_ID);
        BMQTST_ASSERT_EQ(push->msgId(), guid);
        BMQTST_ASSERT_EQ(push->data(), data_sp);
        BMQTST_ASSERT_EQ(push->subQueueInfos().size(), subQueueInfos.size());
    }

    {
        PVV("PUSH without payload");

        const bmqp::Protocol::SubQueueInfosArray subQueueInfos =
            makeSubQueueInfos(alloc);

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<
                mqbnet::ChannelImplicitPayloadPushItem>(
                alloc,
                k_QUEUE_ID,
                guid,
                0,
                bmqt::CompressionAlgorithmType::e_NONE,
                bmqp::MessagePropertiesInfo(),
                subQueueInfos,
                alloc));

        BMQTST_ASSERT_EQ(item->type(),
                         mqbnet::ChannelItemType::e_IMPLICIT_PAYLOAD_PUSH);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_PUSH);

        const mqbnet::ChannelImplicitPayloadPushItem* push =
            item->the<mqbnet::ChannelImplicitPayloadPushItem>();
        BMQTST_ASSERT_EQ(push->queueId(), k_QUEUE_ID);
        BMQTST_ASSERT_EQ(push->msgId(), guid);
        BMQTST_ASSERT_EQ(push->subQueueInfos().size(), subQueueInfos.size());
    }

    {
        PVV("ACK");

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelAckItem>(
                alloc,
                1,
                2,
                guid,
                k_QUEUE_ID));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_ACK);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_ACK);

        const mqbnet::ChannelAckItem* ack =
            item->the<mqbnet::ChannelAckItem>();
        BMQTST_ASSERT_EQ(ack->status(), 1);
        BMQTST_ASSERT_EQ(ack->correlationId(), 2);
        BMQTST_ASSERT_EQ(ack->guid(), guid);
        BMQTST_ASSERT_EQ(ack->queueId(), k_QUEUE_ID);
    }

    {
        PVV("CONFIRM");

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelConfirmItem>(
                alloc,
                k_QUEUE_ID,
                k_SUBQUEUE_ID,
                guid));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_CONFIRM);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_CONFIRM);

        const mqbnet::ChannelConfirmItem* confirm =
            item->the<mqbnet::ChannelConfirmItem>();
        BMQTST_ASSERT_EQ(confirm->queueId(), k_QUEUE_ID);
        BMQTST_ASSERT_EQ(confirm->subQueueId(), k_SUBQUEUE_ID);
        BMQTST_ASSERT_EQ(confirm->guid(), guid);
    }

    {
        PVV("REJECT");

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelRejectItem>(
                alloc,
                k_QUEUE_ID,
                k_SUBQUEUE_ID,
                guid));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_REJECT);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_REJECT);

        const mqbnet::ChannelRejectItem* reject =
            item->the<mqbnet::ChannelRejectItem>();
        BMQTST_ASSERT_EQ(reject->queueId(), k_QUEUE_ID);
        BMQTST_ASSERT_EQ(reject->subQueueId(), k_SUBQUEUE_ID);
        BMQTST_ASSERT_EQ(reject->guid(), guid);
    }

    {
        PVV("BLOB");

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelBlobItem>(
                alloc,
                data_sp,
                bmqp::EventType::e_CONTROL,
                state_sp));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_BLOB);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_CONTROL);

        const mqbnet::ChannelBlobItem* blob =
            item->the<mqbnet::ChannelBlobItem>();
        BMQTST_ASSERT_EQ(blob->data(), data_sp);
    }

    {
        PVV("WAKE UP");

        bslma::ManagedPtr<mqbnet::ChannelItem> item(
            bslma::ManagedPtrUtil::allocateManaged<mqbnet::ChannelWakeUpItem>(
                alloc));

        BMQTST_ASSERT_EQ(item->type(), mqbnet::ChannelItemType::e_WAKE_UP);
        BMQTST_ASSERT_EQ(item->eventType(), bmqp::EventType::e_UNDEFINED);
    }
}

static void test2_state()
// ------------------------------------------------------------------------
// STATE
//
// Concerns:
//   An item can be claimed for writing unless its state was canceled.
//   Once claimed, the item can no longer be canceled.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("STATE");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    bdlbb::PooledBlobBufferFactory bufferFactory(k_BUFFER_SIZE, alloc);

    const bsl::shared_ptr<const bdlbb::Blob> data_sp = makeBlob(&bufferFactory,
                                                                k_BUFFER_SIZE,
                                                                alloc);

    {
        PVV("No state");

        mqbnet::ChannelPutItem item(bmqp::PutHeader(),
                                    data_sp,
                                    bsl::shared_ptr<bmqu::AtomicState>());

        BMQTST_ASSERT(item.claimForWrite());
    }

    {
        PVV("Canceled state");

        bsl::shared_ptr<bmqu::AtomicState> state_sp;
        state_sp.createInplace(alloc);

        mqbnet::ChannelPutItem item(bmqp::PutHeader(), data_sp, state_sp);

        BMQTST_ASSERT(state_sp->cancel());
        BMQTST_ASSERT(!item.claimForWrite());
    }

    {
        PVV("Processed state");

        bsl::shared_ptr<bmqu::AtomicState> state_sp;
        state_sp.createInplace(alloc);

        mqbnet::ChannelPutItem item(bmqp::PutHeader(), data_sp, state_sp);

        BMQTST_ASSERT(item.claimForWrite());
        BMQTST_ASSERT(!state_sp->cancel());
    }
}

static void testN1_construction()
// ------------------------------------------------------------------------
// CONSTRUCTION
//
// Concerns:
//   Measure the size of each item type and the time to allocate, construct
//   and destroy it, using a per-type pool as `mqbnet::Channel` does.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CONSTRUCTION");

    bslma::Allocator* alloc = &bslma::NewDeleteAllocator::singleton();
    bslma::DefaultAllocatorGuard guard(alloc);

    bdlbb::PooledBlobBufferFactory bufferFactory(k_BUFFER_SIZE, alloc);

    const ItemInputs inputs(makeBlob(&bufferFactory, k_BUFFER_SIZE, alloc),
                            alloc);

    bmqtst::Table results(alloc);

    benchmarkCreation<mqbnet::ChannelPutItem>(&results,
                                              "ChannelPutItem",
                                              inputs);
    benchmarkCreation<mqbnet::ChannelExplicitPayloadPushItem>(
        &results,
        "ChannelExplicitPayloadPushItem",
        inputs);
    benchmarkCreation<mqbnet::ChannelImplicitPayloadPushItem>(
        &results,
        "ChannelImplicitPayloadPushItem",
        inputs);
    benchmarkCreation<mqbnet::ChannelAckItem>(&results,
                                              "ChannelAckItem",
                                              inputs);
    benchmarkCreation<mqbnet::ChannelConfirmItem>(&results,
                                                  "ChannelConfirmItem",
                                                  inputs);
    benchmarkCreation<mqbnet::ChannelRejectItem>(&results,
                                                 "ChannelRejectItem",
                                                 inputs);
    benchmarkCreation<mqbnet::ChannelBlobItem>(&results,
                                               "ChannelBlobItem",
                                               inputs);
    benchmarkCreation<mqbnet::ChannelWakeUpItem>(&results,
                                                 "ChannelWakeUpItem",
                                                 inputs);

    results.print(bsl::cout);
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    switch (_testCase) {
    case 0:
    case 1: test1_breathingTest(); break;
    case 2: test2_state(); break;
    case -1: testN1_construction(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << endl;
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}
