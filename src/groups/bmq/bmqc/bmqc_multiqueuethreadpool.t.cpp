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

#include <bmqc_multiqueuethreadpool.h>

#include <bmqc_monitoredqueue_bdlccfixedqueue.h>
#include <bmqu_memoutstream.h>
#include <bmqu_printutil.h>

// BDE
#include <bdlcc_fixedqueue.h>
#include <bdlcc_objectpool.h>
#include <bdlf_bind.h>
#include <bdlf_placeholder.h>
#include <bdlmt_threadpool.h>
#include <bdlt_timeunitratio.h>
#include <bsl_iostream.h>
#include <bsl_limits.h>
#include <bsl_map.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslma_allocator.h>
#include <bslma_managedptr.h>
#include <bslmt_latch.h>
#include <bslmt_threadattributes.h>
#include <bslmt_threadutil.h>
#include <bsls_assert.h>
#include <bsls_timeinterval.h>
#include <bsls_timeutil.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

struct TestItem {
  private:
    // PRIVATE DATA
    int d_value;

  public:
    // CREATORS
    TestItem()
    : d_value(0)
    {
        // NOTHING
    }

    // MANIPULATORS
    int& value() { return d_value; }
};

typedef bmqc::MultiQueueThreadPool<TestItem> MQTP;

static MQTP::Queue*
queueCreator(int                               queueId,
             bslma::Allocator*                 allocator,
             int                               fixedQueueSize,
             bsl::map<int, bsl::vector<int> >* queueContextMap)
{
    PV("Creating queue [queueId: " << queueId << "]\n");

    queueContextMap->insert(
        bsl::make_pair(queueId, bsl::vector<int>(allocator)));

    return new (*allocator) MQTP::Queue(fixedQueueSize, allocator);
}

static void eventCb(bsl::map<int, bsl::vector<int> >* queueContextMap,
                    int                               queueId,
                    const MQTP::EventSp&              event)
{
    if (event) {
        // Non-empty event pointer means user event

        bsl::map<int, bsl::vector<int> >::iterator iter =
            queueContextMap->find(queueId);
        BSLS_ASSERT_OPT(iter != queueContextMap->end());
        iter->second.push_back(event->value());
    }
}

static MQTP::EventFn
eventCbCreator(bsl::map<int, bsl::vector<int> >* queueContextMap,
               int                               queueId,
               BSLA_MAYBE_UNUSED bsls::AtomicInt64* lastProcessingStartTime,
               bslma::Allocator*                    allocator)
{
    return bdlf::BindUtil::bindS(allocator,
                                 &eventCb,
                                 queueContextMap,
                                 queueId,
                                 bdlf::PlaceHolders::_1);
}

static MQTP::Queue* performanceTestQueueCreator(BSLA_MAYBE_UNUSED int queueId,
                                                bslma::Allocator* allocator,
                                                int fixedQueueSize)
{
    return new (*allocator) MQTP::Queue(fixedQueueSize, allocator);
}

void performanceTestEventCb(BSLA_MAYBE_UNUSED const MQTP::EventSp&)
{
    // NOTHING
}

static MQTP::EventFn performanceTestEventCbCreator(
    BSLA_MAYBE_UNUSED int queueId,
    BSLA_MAYBE_UNUSED bsls::AtomicInt64* lastProcessingStartTime,
    bslma::Allocator*                    allocator)
{
    return bdlf::BindUtil::bindS(allocator,
                                 &performanceTestEventCb,
                                 bdlf::PlaceHolders::_1);
}

/// @brief Thread function that keeps enqueuing into queue `0` until the
///        MQTP refuses the event.
class EnqueueUntilRefusedFn {
  private:
    // DATA
    MQTP*             d_mqtp_p;
    bslmt::Latch*     d_firstEnqueued_p;
    bslma::Allocator* d_allocator_p;

  public:
    // CREATORS

    /// @brief Create a thread function enqueuing into the specified `mqtp`.
    ///
    /// @param mqtp          The MQTP to enqueue into.
    /// @param firstEnqueued Latch to arrive at after the first successful
    ///                      enqueue.
    /// @param allocator     Allocator for the events.
    EnqueueUntilRefusedFn(MQTP*             mqtp,
                          bslmt::Latch*     firstEnqueued,
                          bslma::Allocator* allocator)
    : d_mqtp_p(mqtp)
    , d_firstEnqueued_p(firstEnqueued)
    , d_allocator_p(allocator)
    {
        BSLS_ASSERT_OPT(d_mqtp_p);
        BSLS_ASSERT_OPT(d_firstEnqueued_p);
        BSLS_ASSERT_OPT(d_allocator_p);
    }

    // ACCESSORS

    /// @brief Enqueue events until the MQTP refuses one.
    void operator()() const
    {
        bool arrived = false;
        while (true) {
            MQTP::EventSp event;
            event.createInplace(d_allocator_p);
            if (0 != d_mqtp_p->enqueueEvent(bslmf::MovableRefUtil::move(event),
                                            0)) {
                break;  // BREAK
            }

            if (!arrived) {
                d_firstEnqueued_p->arrive();
                arrived = true;
            }
        }
    }
};

struct PerformanceTestObject {
    int d_value;
};

typedef bdlcc::ObjectPool<PerformanceTestObject> PerformanceTestObjectPool;

static void performanceTestFixedQueuePopper(
    bdlcc::FixedQueue<PerformanceTestObject*>* queue,
    PerformanceTestObjectPool*                 pool)
{
    while (true) {
        PerformanceTestObject* obj = queue->popFront();
        if (!obj) {
            break;  // BREAK
        }

        pool->releaseObject(obj);
    }
}

static void printProcessedItems(int numItems, bsls::Types::Int64 elapsedTime)
{
    const double numSeconds = static_cast<double>(elapsedTime) / 1000000000LL;
    const bsls::Types::Int64 itemsPerSec = numItems / numSeconds;

    bsl::cout << "Processed " << numItems << " items in "
              << bmqu::PrintUtil::prettyTimeInterval(elapsedTime) << ". "
              << bmqu::PrintUtil::prettyNumber(itemsPerSec) << "/s" << "\n";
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
//   Exercise basic functionality before beginning testing in earnest.
//   Probe that functionality to discover basic errors.
//
// Testing:
//   Basic functionality.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelperUtil::ignoreCheckDefAlloc() = true;
    // Ignore default allocator check for now because instantiating the
    // 'MQTP::Config' object fails the default allocator check for a
    // reason yet to be identified (the source appears to be in
    // 'bmqc::MultiQueueThreadPoolUtil::defaultCreator<int>()').

    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bslma::Allocator* allocator = bmqtst::TestHelperUtil::allocator();

    // CONSTANTS
    const int k_NUM_QUEUES       = 3;
    const int k_FIXED_QUEUE_SIZE = 10;

    bsl::map<int, bsl::vector<int> > queueContextMap(allocator);

    bdlmt::ThreadPool threadPool(
        bslmt::ThreadAttributes(),        // default
        3,                                // minThreads
        3,                                // maxThreads
        bsl::numeric_limits<int>::max(),  // maxIdleTime
        allocator);
    BSLS_ASSERT_OPT(threadPool.start() == 0);

    MQTP::Config config(
        k_NUM_QUEUES,
        &threadPool,
        bdlf::BindUtil::bindS(
            allocator,
            &eventCbCreator,
            &queueContextMap,
            bdlf::PlaceHolders::_1,  // queueId
            bdlf::PlaceHolders::_2,  // lastProcessingStartTime
            allocator),
        bdlf::BindUtil::bindS(allocator,
                              &queueCreator,
                              bdlf::PlaceHolders::_1,  // queueId
                              bdlf::PlaceHolders::_2,  // allocator
                              k_FIXED_QUEUE_SIZE,
                              &queueContextMap),
        allocator);

    MQTP mfqtp(config, allocator);
    BMQTST_ASSERT_EQ(mfqtp.isStarted(), false);
    BMQTST_ASSERT_EQ(mfqtp.numQueues(), 0);
    BMQTST_ASSERT_EQ(mfqtp.start(), 0);
    BMQTST_ASSERT_NE(mfqtp.start(), 0);  // MQTP has already been started
    BMQTST_ASSERT_EQ(mfqtp.isStarted(), true);
    BMQTST_ASSERT_EQ(mfqtp.numQueues(), k_NUM_QUEUES);

    {
        MQTP::EventSp event;
        event.createInplace(allocator);
        event->value() = 0;
        mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 0);
    }
    {
        MQTP::EventSp event;
        event.createInplace(allocator);
        event->value() = 1;
        mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 1);
    }
    {
        MQTP::EventSp event;
        event.createInplace(allocator);
        event->value() = 2;
        mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 2);
    }
    {
        MQTP::EventSp event;
        event.createInplace(allocator);
        event->value() = 3;
        mfqtp.enqueueEventOnAllQueues(bslmf::MovableRefUtil::move(event));
    }

    mfqtp.stop();
    BMQTST_ASSERT_EQ(mfqtp.isStarted(), false);
    BMQTST_ASSERT_EQ(mfqtp.numQueues(), 0);

    BMQTST_ASSERT_EQ(queueContextMap[0].size(), 2U);
    BMQTST_ASSERT_EQ(queueContextMap[0][0], 0);
    BMQTST_ASSERT_EQ(queueContextMap[0][1], 3);

    BMQTST_ASSERT_EQ(queueContextMap[0].size(), 2U);
    BMQTST_ASSERT_EQ(queueContextMap[1][0], 1);
    BMQTST_ASSERT_EQ(queueContextMap[1][1], 3);

    BMQTST_ASSERT_EQ(queueContextMap[0].size(), 2U);
    BMQTST_ASSERT_EQ(queueContextMap[2][0], 2);
    BMQTST_ASSERT_EQ(queueContextMap[2][1], 3);

    threadPool.stop();
}

static void test2_enqueueDuringStop()
// ------------------------------------------------------------------------
// ENQUEUE DURING STOP
//
// Concerns:
//   Another thread may enqueue while `stop()` runs.  `stop()` returns,
//   and once it has started, the event is dropped and a non-zero value is
//   returned.
//
// Testing:
//   stop()
//   enqueueEvent()
//   enqueueEventOnAllQueues()
// ------------------------------------------------------------------------
{
    bmqtst::TestHelperUtil::ignoreCheckDefAlloc() = true;

    bmqtst::TestHelper::printTestName("ENQUEUE DURING STOP");

    bslma::Allocator* allocator = bmqtst::TestHelperUtil::allocator();

    const int k_NUM_QUEUES       = 2;
    const int k_FIXED_QUEUE_SIZE = 10;

    bdlmt::ThreadPool threadPool(
        bslmt::ThreadAttributes(),        // default
        k_NUM_QUEUES,                     // minThreads
        k_NUM_QUEUES,                     // maxThreads
        bsl::numeric_limits<int>::max(),  // maxIdleTime
        allocator);
    BSLS_ASSERT_OPT(threadPool.start() == 0);

    MQTP::Config config(
        k_NUM_QUEUES,
        &threadPool,
        bdlf::BindUtil::bindS(allocator,
                              &performanceTestEventCbCreator,
                              bdlf::PlaceHolders::_1,  // queueId
                              bdlf::PlaceHolders::_2,  // lastProcessingTime
                              allocator),
        bdlf::BindUtil::bindS(allocator,
                              &performanceTestQueueCreator,
                              bdlf::PlaceHolders::_1,  // queueId
                              bdlf::PlaceHolders::_2,  // allocator
                              k_FIXED_QUEUE_SIZE),
        allocator);

    MQTP mqtp(config, allocator);
    BMQTST_ASSERT_EQ(mqtp.start(), 0);

    bslmt::Latch                firstEnqueued(1);
    bslmt::ThreadUtil::Handle   producer;
    BSLA_MAYBE_UNUSED const int rc = bslmt::ThreadUtil::createWithAllocator(
        &producer,
        EnqueueUntilRefusedFn(&mqtp, &firstEnqueued, allocator),
        allocator);
    BSLS_ASSERT_OPT(rc == 0);

    firstEnqueued.wait();
    mqtp.stop();
    bslmt::ThreadUtil::join(producer);

    MQTP::EventSp event;
    event.createInplace(allocator);
    BMQTST_ASSERT_NE(mqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 0),
                     0);

    event.createInplace(allocator);
    BMQTST_ASSERT_NE(
        mqtp.enqueueEventOnAllQueues(bslmf::MovableRefUtil::move(event)),
        0);

    threadPool.stop();
}

static void testN1_performance()
// ------------------------------------------------------------------------
// PERFORMANCE TEST
//
// Concerns:
//  a) Check the overhead of the MQTP over a bdlcc::FixedQueue
//
// Plan:
//  1) Create a MQTP with a single queue and enqueue events as quickly as
//     possible on it.  See how many we can process in a few seconds.
//  2) Do the same with a bdlcc::FixedQueue
//
// Testing:
//  Performance
// ------------------------------------------------------------------------
{
    bmqtst::TestHelperUtil::ignoreCheckDefAlloc() = true;

    bmqtst::TestHelper::printTestName("PERFORMANCE TEST");

    // CONSTANTS
    const int k_NUM_QUEUES       = 1;
    const int k_NUM_ITERATIONS   = 10 * 1000 * 1000;  // 10 M
    const int k_FIXED_QUEUE_SIZE = 250 * 1000;        // 250K

    bdlmt::ThreadPool threadPool(
        bslmt::ThreadAttributes(),        // default
        3,                                // minThreads
        3,                                // maxThreads
        bsl::numeric_limits<int>::max(),  // maxIdleTime
        bmqtst::TestHelperUtil::allocator());
    BSLS_ASSERT_OPT(threadPool.start() == 0);

    // Test with MQTP
    PRINT("====");
    PRINT("MQTP");
    PRINT("====");

    MQTP::Config config(
        k_NUM_QUEUES,
        &threadPool,
        bdlf::BindUtil::bindS(
            bmqtst::TestHelperUtil::allocator(),
            &performanceTestEventCbCreator,
            bdlf::PlaceHolders::_1,  // queueId
            bdlf::PlaceHolders::_2,  // lastProcessingStartTime
            bmqtst::TestHelperUtil::allocator()),
        bdlf::BindUtil::bindS(bmqtst::TestHelperUtil::allocator(),
                              &performanceTestQueueCreator,
                              bdlf::PlaceHolders::_1,  // queueId
                              bdlf::PlaceHolders::_2,  // allocator
                              k_FIXED_QUEUE_SIZE),
        bmqtst::TestHelperUtil::allocator());

    MQTP mfqtp(config, bmqtst::TestHelperUtil::allocator());
    BSLS_ASSERT_OPT(mfqtp.start() == 0);

    // 1.
    bsls::Types::Int64 startTime = bsls::TimeUtil::getTimer();
    PRINT("Enqueuing " << k_NUM_ITERATIONS << " items.");
    for (int i = 0; i < k_NUM_ITERATIONS; ++i) {
        MQTP::EventSp event;
        event.createInplace(bmqtst::TestHelperUtil::allocator());
        event->value() = 0;
        mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 0);
    }
    PRINT("Enqueued " << k_NUM_ITERATIONS << " items.");

    mfqtp.waitUntilEmpty();
    bsls::Types::Int64 endTime = bsls::TimeUtil::getTimer();

    printProcessedItems(k_NUM_ITERATIONS, endTime - startTime);

    // 2. .. again
    PRINT("Enqueuing " << k_NUM_ITERATIONS << " items ...");
    startTime = bsls::TimeUtil::getTimer();
    for (int i = 0; i < k_NUM_ITERATIONS; ++i) {
        MQTP::EventSp event;
        event.createInplace(bmqtst::TestHelperUtil::allocator());
        event->value() = 0;
        mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 0);
    }
    PRINT("Enqueued " << k_NUM_ITERATIONS << " items.");

    mfqtp.waitUntilEmpty();
    endTime = bsls::TimeUtil::getTimer();

    printProcessedItems(k_NUM_ITERATIONS, endTime - startTime);

    PRINT("Stopping mfqtp ...");
    mfqtp.stop();

    // Now test with fixedQueue
    PRINT("=================");
    PRINT("bdlcc::FixedQueue");
    PRINT("=================");

    PerformanceTestObjectPool                 objectPool(-1,
                                         bmqtst::TestHelperUtil::allocator());
    bdlcc::FixedQueue<PerformanceTestObject*> fixedQueue(
        k_FIXED_QUEUE_SIZE,
        bmqtst::TestHelperUtil::allocator());

    // #1
    threadPool.enqueueJob(
        bdlf::BindUtil::bindS(bmqtst::TestHelperUtil::allocator(),
                              &performanceTestFixedQueuePopper,
                              &fixedQueue,
                              &objectPool));

    PRINT("Enqueuing " << k_NUM_ITERATIONS << " items ...");
    startTime = bsls::TimeUtil::getTimer();
    for (int i = 0; i < k_NUM_ITERATIONS; ++i) {
        PerformanceTestObject* obj = objectPool.getObject();
        obj->d_value               = 0;
        fixedQueue.pushBack(obj);
    }
    fixedQueue.pushBack(0);
    PRINT("Enqueued " << k_NUM_ITERATIONS << " items.");

    while (!fixedQueue.isEmpty()) {
        bslmt::ThreadUtil::yield();
    }
    endTime = bsls::TimeUtil::getTimer();

    printProcessedItems(k_NUM_ITERATIONS, endTime - startTime);

    // #2 .. again
    threadPool.enqueueJob(
        bdlf::BindUtil::bindS(bmqtst::TestHelperUtil::allocator(),
                              &performanceTestFixedQueuePopper,
                              &fixedQueue,
                              &objectPool));

    PRINT("Enqueuing " << k_NUM_ITERATIONS << " items ...");
    startTime = bsls::TimeUtil::getTimer();
    for (int i = 0; i < k_NUM_ITERATIONS; ++i) {
        PerformanceTestObject* obj = objectPool.getObject();
        obj->d_value               = 0;
        fixedQueue.pushBack(obj);
    }
    fixedQueue.pushBack(0);
    PRINT("Enqueued " << k_NUM_ITERATIONS << " items.");

    while (!fixedQueue.isEmpty()) {
        bslmt::ThreadUtil::yield();
    }
    endTime = bsls::TimeUtil::getTimer();

    printProcessedItems(k_NUM_ITERATIONS, endTime - startTime);
}

//=============================================================================
//                                MAIN PROGRAM
//-----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    switch (guard.testCase()) {
    case 0:
    case 2: test2_enqueueDuringStop(); break;
    case 1: test1_breathingTest(); break;
    case -1: testN1_performance(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
