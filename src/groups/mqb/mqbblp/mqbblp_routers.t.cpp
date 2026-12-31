// Copyright 2023 Bloomberg Finance L.P.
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

#include <mqbblp_routers.h>

// BMQ
#include <bmqp_crc32c.h>
#include <bmqp_event.h>
#include <bmqp_messageguidgenerator.h>
#include <bmqp_protocol.h>
#include <bmqt_messageguid.h>

// MQB
#include <mqbcfg_brokerconfig.h>
#include <mqbmock_cluster.h>
#include <mqbmock_domain.h>
#include <mqbmock_queue.h>
#include <mqbmock_queuehandle.h>
#include <mqbs_inmemorystorage.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlbb_blobutil.h>
#include <bdlbb_pooledblobbufferfactory.h>
#include <bsla_annotations.h>
#include <bsls_platform.h>
#include <bsls_protocoltest.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>
#include <bsl_memory.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

namespace BloombergLP {

/// Mechanism to mock QueueHandle and StorageIterator for Router testing.
struct TestStorage {
    bslma::Allocator* d_allocator_p;

    unsigned int                             d_subQueueId;
    mqbconfm::Domain                         d_domainCfg;
    mqbu::CapacityMeter                      d_capacityMeter;
    mqbu::StorageKey                         d_storageKey;
    mqbmock::Cluster                         d_cluster;
    mqbmock::Domain                          d_domain;
    mqbs::InMemoryStorage                    d_storage;
    bslma::ManagedPtr<mqbi::StorageIterator> d_iterator;
    bdlbb::PooledBlobBufferFactory           d_bufferFactory;

    bsl::shared_ptr<mqbmock::Queue> d_queue_sp;

    TestStorage(unsigned int subQueueId, bslma::Allocator* allocator)
    : d_allocator_p(bslma::Default::allocator(allocator))
    , d_subQueueId(subQueueId)
    , d_domainCfg(d_allocator_p)
    , d_capacityMeter(bsl::string("cm", d_allocator_p), 0, d_allocator_p)
    , d_storageKey(d_subQueueId)
    , d_cluster(d_allocator_p)
    , d_domain(&d_cluster,
               d_allocator_p)  // Use domain only to hold mqbstat::StatContext
    , d_storage(0,             // No FileStore
                bmqt::Uri("uri", d_allocator_p),
                d_storageKey,
                &d_domain,
                1,
                d_domainCfg,
                &d_capacityMeter,
                d_allocator_p)
    , d_iterator(d_storage.getIterator(mqbu::StorageKey()))
    , d_bufferFactory(32, d_allocator_p)
    , d_queue_sp(
          bsl::allocate_shared<mqbmock::Queue>(d_allocator_p,
                                               static_cast<mqbi::Domain*>(0)))
    {
        bmqt::MessageGUID guid;
        guid.fromHex("00000000000000000000000000000001");
        mqbi::StorageMessageAttributes     attributes;
        const bsl::shared_ptr<bdlbb::Blob> appData =
            bsl::allocate_shared<bdlbb::Blob>(d_allocator_p, &d_bufferFactory);
        const bsl::shared_ptr<bdlbb::Blob> options =
            bsl::allocate_shared<bdlbb::Blob>(d_allocator_p, &d_bufferFactory);
        // TODO: put data for Expression evaluation

        mqbi::StorageResult::Enum rc =
            d_storage.put(&attributes, guid, appData, options);

        BMQTST_ASSERT_EQ(rc, mqbi::StorageResult::e_SUCCESS);
    }

    ~TestStorage() { d_storage.removeAll(mqbu::StorageKey()); }

    mqbmock::QueueHandle getHandle()
    {
        bsl::shared_ptr<mqbi::QueueHandleRequesterContext> clientContext =
            bsl::allocate_shared<mqbi::QueueHandleRequesterContext>(
                d_allocator_p);
        clientContext->setDescription("test.tsk:1");
        bmqp_ctrlmsg::QueueHandleParameters handleParameters(d_allocator_p);

        return mqbmock::QueueHandle(d_queue_sp,
                                    clientContext,
                                    0,  // stats,
                                    handleParameters,
                                    d_allocator_p);
    }
};

class Visitor : public mqbblp::Routers::Visitor {
  public:
    mqbi::QueueHandle*         d_handle;
    unsigned int               d_subQueueId;
    mqbblp::Routers::Consumer* d_consumer;

    Visitor()
    : d_handle(0)
    , d_subQueueId(bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID)
    , d_consumer(0)
    {
        // NOTHING
    }
    ~Visitor() BSLS_KEYWORD_OVERRIDE;

    bool visit(mqbi::QueueHandle*         handle,
               mqbblp::Routers::Consumer* consumer,
               unsigned int downstreamSubscriptionId) BSLS_KEYWORD_OVERRIDE
    {
        d_subQueueId = downstreamSubscriptionId;
        d_consumer   = consumer;
        d_handle     = handle;

        return true;
    }
};

Visitor::~Visitor()
{
    // NOTHING
}

struct Item {
    int d_i;

    Item(int i)
    : d_i(i)
    {
    }
    bool operator==(const Item& other) const { return d_i == other.d_i; }
};

}

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_registry()
// ------------------------------------------------------------------------
// Testing mqbblp::Routers::Registry::record functionality
//
//  1. Subsequent call with the same 'key' returns the original item.
//  2. Release of last mqbblp::Routers::Registry::SharedItem should erase
//     the item from the registry.
// ------------------------------------------------------------------------
{
    typedef mqbblp::Routers::Registry<int, Item> Registry;

    Registry registry(bmqtst::TestHelperUtil::allocator());
    Item     value13(13);
    Item     value14(14);
    int      key12 = 12;

    {
        Registry::SharedItem si1 = registry.record(key12, value13);
        BMQTST_ASSERT_EQ(registry.size(), size_t(1));

        BMQTST_ASSERT(si1->value() == value13);

        Registry::SharedItem si2 = registry.record(key12, value14);

        BMQTST_ASSERT_EQ(registry.size(), size_t(1));

        BMQTST_ASSERT(si2->value() == value13);
    }
    BMQTST_ASSERT_EQ(registry.size(), size_t(0));
}

static void test2_priority()
// ------------------------------------------------------------------------
// Testing mqbblp::Routers::Expressions, mqbblp::Routers::Consumers, and
// mqbblp::Routers::Priority combination for memory leaks.
//
// Priority (weakly) registers Subscribers, Subscriber owns SharedItem
// reference to Consumer.
// ------------------------------------------------------------------------
{
    mqbblp::Routers::Expressions expressions(
        bmqtst::TestHelperUtil::allocator());

    expressions.record(
        bmqp_ctrlmsg::Expression(bmqtst::TestHelperUtil::allocator()),
        mqbblp::Routers::Expression());

    bsls::ObjectBuffer<mqbmock::QueueHandle> handle;

    mqbblp::Routers::Consumers consumers(bmqtst::TestHelperUtil::allocator());
    const unsigned int         subQueueId           = 13;
    mqbblp::Routers::Consumers::SharedItem consumer = consumers.record(
        handle.address(),
        mqbblp::Routers::Consumer(subQueueId,
                                  true,
                                  bmqtst::TestHelperUtil::allocator()));

    mqbblp::Routers::Priority priority(bmqtst::TestHelperUtil::allocator());

    priority.d_subscribers.record(
        handle.address(),
        mqbblp::Routers::Subscriber(consumer,
                                    bmqtst::TestHelperUtil::allocator()));
}

static void test3_parse()
// ------------------------------------------------------------------------
// Testing mqbblp::Routers::AppContext::load and iterateGroups methods.
//
//  1. One handle with one subscription with one consumer.
//  2. One handle with one subscription with two consumers at different
//     priorities.
//  3. Two handles each with one subscription with two consumers at
//     different priorities.
// ------------------------------------------------------------------------
{
    bmqp_ctrlmsg::StreamParameters streamParams(
        bmqtst::TestHelperUtil::allocator());
    bmqp::SchemaLearner schemaLearner(bmqtst::TestHelperUtil::allocator());
    mqbblp::Routers::QueueRoutingContext queueContext(
        schemaLearner,
        bmqtst::TestHelperUtil::allocator());
    unsigned int subQueueId = 13;
    TestStorage  storage(subQueueId, bmqtst::TestHelperUtil::allocator());

    mqbmock::QueueHandle handle1 = storage.getHandle();

    bmqp_ctrlmsg::SubQueueIdInfo subStreamInfo1(
        bmqtst::TestHelperUtil::allocator());

    bsl::string  appId("foo", bmqtst::TestHelperUtil::allocator());
    unsigned int upstreamSubQueueId = 1;
    subStreamInfo1.appId()          = appId;
    subStreamInfo1.subId()          = subQueueId;

    streamParams.appId() = appId;
    streamParams.subscriptions().resize(1);

    handle1.registerSubStream(subStreamInfo1,
                              upstreamSubQueueId,
                              mqbi::QueueCounts(1, 0));

    int priorityCount = 2;
    int priority      = 2;

    Visitor visitor1, visitor2;

    {
        bmqp_ctrlmsg::Subscription& subscription =
            streamParams.subscriptions()[0];

        subscription.sId()        = 33;
        subscription.expression() = bmqp_ctrlmsg::Expression();
        subscription.consumers().resize(1);

        {
            bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[0];

            ci.consumerPriority()       = priority;
            ci.consumerPriorityCount()  = priorityCount;
            ci.maxUnconfirmedMessages() = 1024;
            ci.maxUnconfirmedBytes()    = 1024;
        }

        handle1.setStreamParameters(streamParams);

        // One consumer with one subscription
        {
            mqbblp::Routers::AppContext appContext(
                &queueContext,
                bmqtst::TestHelperUtil::allocator());
            bmqu::MemOutStream errorStream(
                bmqtst::TestHelperUtil::allocator());
            appContext.load(&handle1,
                            &errorStream,
                            subStreamInfo1.subId(),
                            upstreamSubQueueId,
                            streamParams,
                            0);
            BMQTST_ASSERT_EQ(errorStream.str(), "");
            BMQTST_ASSERT_EQ(appContext.finalize(), size_t(priorityCount));
            appContext.registerSubscriptions();

            mqbblp::Routers::RoundRobin router(appContext.d_priorities);
            BMQTST_ASSERT_EQ(router.iterateGroups(visitor1),
                             mqbblp::Routers::e_SUCCESS);

            BMQTST_ASSERT_EQ(&handle1, visitor1.d_handle);
            BMQTST_ASSERT_EQ(subscription.sId(), visitor1.d_subQueueId);
        }
        // Two consumers with different priorities with one subscription
        subscription.consumers().resize(2);
        {
            bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[1];
            ci.consumerPriority()          = priority - 1;
            ci.consumerPriorityCount()     = priorityCount;
            ci.maxUnconfirmedMessages()    = 1024;
            ci.maxUnconfirmedBytes()       = 1024;
        }
        handle1.setStreamParameters(streamParams);
        {
            mqbblp::Routers::AppContext appContext(
                &queueContext,
                bmqtst::TestHelperUtil::allocator());
            bmqu::MemOutStream errorStream(
                bmqtst::TestHelperUtil::allocator());

            appContext.load(&handle1,
                            &errorStream,
                            subStreamInfo1.subId(),
                            upstreamSubQueueId,
                            streamParams,
                            0);
            BMQTST_ASSERT_EQ(errorStream.str(), "");
            BMQTST_ASSERT_EQ(appContext.finalize(), size_t(priorityCount));
            appContext.registerSubscriptions();

            mqbblp::Routers::RoundRobin router(appContext.d_priorities);

            BMQTST_ASSERT_EQ(router.iterateGroups(visitor1),
                             mqbblp::Routers::e_SUCCESS);

            BMQTST_ASSERT_EQ(&handle1, visitor1.d_handle);
            BMQTST_ASSERT_EQ(subscription.sId(), visitor1.d_subQueueId);
        }
        // Two consumers with two subscriptions
        mqbmock::QueueHandle         handle2 = storage.getHandle();
        bmqp_ctrlmsg::SubQueueIdInfo subStreamInfo2(
            bmqtst::TestHelperUtil::allocator());

        subStreamInfo2.appId() = appId;
        subStreamInfo2.subId() = 14;

        handle2.registerSubStream(subStreamInfo2,
                                  upstreamSubQueueId,
                                  mqbi::QueueCounts(1, 0));

        handle2.setStreamParameters(streamParams);

        {
            mqbblp::Routers::AppContext appContext(
                &queueContext,
                bmqtst::TestHelperUtil::allocator());
            bmqu::MemOutStream errorStream(
                bmqtst::TestHelperUtil::allocator());

            mqbblp::Routers::RoundRobin router(appContext.d_priorities);

            appContext.load(&handle1,
                            &errorStream,
                            subStreamInfo1.subId(),
                            upstreamSubQueueId,
                            streamParams,
                            0);
            BMQTST_ASSERT_EQ(errorStream.str(), "");
            appContext.load(&handle2,
                            &errorStream,
                            subStreamInfo2.subId(),
                            upstreamSubQueueId,
                            streamParams,
                            0);
            BMQTST_ASSERT_EQ(errorStream.str(), "");
            BMQTST_ASSERT_EQ(appContext.finalize(), size_t(2 * priorityCount));
            appContext.registerSubscriptions();

            BMQTST_ASSERT_EQ(router.iterateGroups(visitor1),
                             mqbblp::Routers::e_SUCCESS);

            BMQTST_ASSERT_EQ(router.iterateGroups(visitor2),
                             mqbblp::Routers::e_SUCCESS);

            BMQTST_ASSERT_EQ(visitor2.d_handle, visitor1.d_handle);
            BMQTST_ASSERT_EQ(visitor2.d_subQueueId, visitor1.d_subQueueId);

            BMQTST_ASSERT_EQ(router.iterateGroups(visitor2),
                             mqbblp::Routers::e_SUCCESS);

            if (visitor1.d_handle == &handle1) {
                BMQTST_ASSERT_EQ(subStreamInfo1.subId(),
                                 visitor1.d_subQueueId);

                BMQTST_ASSERT_EQ(&handle2, visitor2.d_handle);
                BMQTST_ASSERT_EQ(subStreamInfo2.subId(),
                                 visitor2.d_subQueueId);
            }
            else {
                BMQTST_ASSERT_EQ(&handle2, visitor1.d_handle);
                BMQTST_ASSERT_EQ(subscription.sId(), visitor1.d_subQueueId);

                BMQTST_ASSERT_EQ(&handle1, visitor2.d_handle);
                BMQTST_ASSERT_EQ(subscription.sId(), visitor2.d_subQueueId);
            }

            // Verify safe iteration: advance before invalidating,
            // then finalize and registerSubscriptions on the remaining
            // consumer.
            mqbblp::Routers::Consumers& consumers = appContext.d_consumers;
            mqbblp::Routers::Consumers::const_iterator cit = consumers.begin();
            (cit++)->second.lock()->invalidate();
            appContext.finalize();
            BSLS_ASSERT_OPT(cit != consumers.end());
            consumers.value(cit).registerSubscriptions(cit->first);
        }

        BMQTST_ASSERT_EQ(handle2.unregisterSubStream(subStreamInfo1,
                                                     mqbi::QueueCounts(1, 0),
                                                     false),
                         true);
    }

    BMQTST_ASSERT_EQ(handle1.unregisterSubStream(subStreamInfo1,
                                                 mqbi::QueueCounts(1, 0),
                                                 false),
                     true);
}

static void test4_generate()
// ------------------------------------------------------------------------
//  Testing mqbblp::Routers::AppContext::generate method
//
//  Parse two handles each with one subscription with two consumers at
//  different priorities.
//  Generated streamParameters contain one subscription with two
// accumulated consumers.
// ------------------------------------------------------------------------
{
    bmqp_ctrlmsg::StreamParameters in(bmqtst::TestHelperUtil::allocator());
    bmqp::SchemaLearner schemaLearner(bmqtst::TestHelperUtil::allocator());
    mqbblp::Routers::QueueRoutingContext queueContext(
        schemaLearner,
        bmqtst::TestHelperUtil::allocator());
    unsigned int                upstreamSubQueueId = 1;
    mqbblp::Routers::AppContext appContext(
        &queueContext,
        bmqtst::TestHelperUtil::allocator());
    bmqu::MemOutStream errorStream(bmqtst::TestHelperUtil::allocator());

    bsl::string  appId("foo", bmqtst::TestHelperUtil::allocator());
    int          priorityCount = 2;
    int          priority      = 2;
    unsigned int subQueueId    = 13;

    in.appId() = appId;
    in.subscriptions().resize(1);

    {
        bmqp_ctrlmsg::Subscription& subscription = in.subscriptions()[0];

        subscription.consumers().resize(2);
        {
            bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[0];

            ci.consumerPriority()      = priority;
            ci.consumerPriorityCount() = priorityCount;
        }
        {
            bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[1];

            ci.consumerPriority()      = priority - 1;
            ci.consumerPriorityCount() = priorityCount;
        }
    }

    TestStorage storage(subQueueId, bmqtst::TestHelperUtil::allocator());

    mqbmock::QueueHandle handle1 = storage.getHandle();
    mqbmock::QueueHandle handle2 = storage.getHandle();

    appContext
        .load(&handle1, &errorStream, subQueueId, upstreamSubQueueId, in, 0);
    BMQTST_ASSERT_EQ(errorStream.str(), "");
    appContext.load(&handle2,
                    &errorStream,
                    subQueueId + 1,
                    upstreamSubQueueId,
                    in,
                    0);
    BMQTST_ASSERT_EQ(errorStream.str(), "");
    BMQTST_ASSERT_EQ(appContext.finalize(), 2 * size_t(priorityCount));

    bmqp_ctrlmsg::StreamParameters out(bmqtst::TestHelperUtil::allocator());
    appContext.generate(&out);

    BMQTST_ASSERT_EQ(out.subscriptions().size(), size_t(1));
    const bmqp_ctrlmsg::Subscription& subscription = out.subscriptions()[0];

    BMQTST_ASSERT_EQ(subscription.consumers().size(), size_t(2));
    {
        const bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[0];

        BMQTST_ASSERT_EQ(ci.consumerPriority(), priority);
        BMQTST_ASSERT_EQ(ci.consumerPriorityCount(), 2 * priorityCount);
    }
    {
        const bmqp_ctrlmsg::ConsumerInfo& ci = subscription.consumers()[1];

        BMQTST_ASSERT_EQ(ci.consumerPriority(), priority - 1);
        BMQTST_ASSERT_EQ(ci.consumerPriorityCount(), 2 * priorityCount);
    }
}

static void test5_groupsKeepOwnExpression()
// ------------------------------------------------------------------------
//  Testing mqbblp::Routers::AppContext::load with default broker config
//
//  Concerns:
//    Consumers of the same App can subscribe with different expressions.
//    Routing creates one priority group per expression.  Each group must
//    filter messages with its own expression, not with the expression of
//    another group.
//
//  Plan:
//    1. Load two handles of the same App into one `AppContext`, as the
//       queue engine does when it rebuilds routing.  Both handles share
//       the upstream subQueueId of the App.  The first handle subscribes
//       with an expression, the second one without.
//    2. Check that there are two groups and that the subscription id of
//       each group refers to the expression of this group.
// ------------------------------------------------------------------------
{
    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    // Given
    // `main` sets the default broker config: `configureStream` is off.
    bmqp::SchemaLearner                  schemaLearner(alloc);
    mqbblp::Routers::QueueRoutingContext queueContext(schemaLearner, alloc);
    mqbblp::Routers::AppContext          appContext(&queueContext, alloc);
    bmqu::MemOutStream                   errorStream(alloc);

    // One upstream subQueueId per App, one downstream subQueueId per handle.
    const unsigned int upstreamSubQueueId = 1;
    const unsigned int subQueueId         = 13;

    // Consumer which only wants messages matching `x == 1`.
    bmqp_ctrlmsg::StreamParameters filtered(alloc);
    filtered.appId() = "foo";
    filtered.subscriptions().resize(1);
    {
        bmqp_ctrlmsg::Subscription& subscription = filtered.subscriptions()[0];

        subscription.expression().version() =
            bmqp_ctrlmsg::ExpressionVersion::E_VERSION_1;
        subscription.expression().text() = "x == 1";
        subscription.consumers().resize(1);
        subscription.consumers()[0].consumerPriority()      = 1;
        subscription.consumers()[0].consumerPriorityCount() = 1;
    }

    // Consumer of the same App which wants all messages.
    bmqp_ctrlmsg::StreamParameters unfiltered(filtered, alloc);
    unfiltered.subscriptions()[0].expression() = bmqp_ctrlmsg::Expression(
        alloc);

    TestStorage storage(subQueueId, alloc);

    mqbmock::QueueHandle handle1 = storage.getHandle();
    mqbmock::QueueHandle handle2 = storage.getHandle();

    // When
    appContext.load(&handle1,
                    &errorStream,
                    subQueueId,
                    upstreamSubQueueId,
                    filtered,
                    0);
    appContext.load(&handle2,
                    &errorStream,
                    subQueueId + 1,
                    upstreamSubQueueId,
                    unfiltered,
                    0);
    BMQTST_ASSERT_EQ(errorStream.str(), "");
    appContext.finalize();

    // Then
    // One group per distinct expression.
    BMQTST_ASSERT_EQ(appContext.d_groups.size(), 2U);

    for (mqbblp::Routers::PriorityGroups::const_iterator itGroup =
             appContext.d_groups.begin();
         itGroup != appContext.d_groups.end();
         ++itGroup) {
        const mqbblp::Routers::PriorityGroup& group =
            appContext.d_groups.value(itGroup);

        // The group filters messages with the expression behind its
        // subscription id.
        BMQTST_ASSERT_EQ(group.d_itId->value().d_itExpression->key(),
                         itGroup->first);
    }
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    mqbcfg::AppConfig brokerConfig(bmqtst::TestHelperUtil::allocator());
    mqbcfg::BrokerConfig::set(brokerConfig);
    // expect BALL_LOG_ERROR
    switch (_testCase) {
    case 0:
    case 1: test1_registry(); break;
    case 2: test2_priority(); break;
    case 3: test3_parse(); break;
    case 4: test4_generate(); break;
    case 5: test5_groupsKeepOwnExpression(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << "\n";
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}
