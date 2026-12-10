// Copyright 2019-2023 Bloomberg Finance L.P.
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

#ifndef INCLUDED_BMQC_MULTIQUEUETHREADPOOL
#define INCLUDED_BMQC_MULTIQUEUETHREADPOOL

//@PURPOSE: Provide a set of monitored queues processed by a thread pool.
// MultiQueueThreadPool is referred to as MQTP below.
//
//@CLASSES:
//  bmqc::MultiQueueThreadPool: Queues processed by a thread pool
//  bmqc::MultiQueueThreadPoolConfig: Configuration for a MQTP
//
//@DESCRIPTION: This component defines a mechanism,
// 'bmqc::MultiQueueThreadPool', which encapsulates the common pattern of
// creating a number of Queues processed by dedicated threads.
// 'bmqc::MultiQueueThreadPool' is able to route user events to its queues,
// the user is responsible for allocating these events and providing them
// as shared pointers.
// Aside from this common use case, the 'bmqc::MultiQueueThreadPool'
// offers additional options for its operation:
// - Creating it with a 'bdlmt::EventScheduler' allows the
//   'bmqc::MultiQueueThreadPool' to enqueue items on the appropriate queue at
//   the requested time.
//
/// Usage
///-----
// Consider using a 'MultiQueueThreadPool' (MQTP) to process a number of
// important integer messages on three(3) queues.  The first thing we should do
// is establish a more convenient typedef for our MQTP:
//..
//  typedef MultiQueueThreadPool< bmqc::MonitoredFixedQueue<int> > MQTP;
//..
// The context for each of our queues will be a 'bsl::vector<int>' that the
// queue will push its very important integer messages into, and that we'll be
// able to example to verify that the messages were processed correctly.
//..
//  bsl::map<int, bsl::vector<int> > queueContextMap;
//..
//
// Now we can start by defining two functions: the queue creator, and the
// event handler.  The queue creator is responsible for constructing one of
// the queues used by the MQTP and to perform any other necessary
// initialization for the queue.
//..
//  MQTP::Queue* queueCreator(int                     queueId,
//                            bslma::Allocator       *allocator)
//  {
//      return new (*allocator) MQTP::Queue(10, allocator);
//  }
//..
//
// Now, our event handler can simply push the integers it receives into its
// context vector.
//..
//  void eventCb(const MQTP::EventSp &event)
//  {
//      if (event) {
//          // Non-empty `event` means user event
//          // Do some work with `event`:
//          bsl::cout << event->object() << bsl::endl;
//      } else {
//          // Empty `event` means empty queue event
//      }
//  }
//..
// Notice that an empty `event` shared pointer passed to the callback is a
// a valid case and it means "queue is empty" event.  Non-empty `event` always
// means a user event.
//
// Since each queue gets its own event callback, we define a creator function
// that returns the callback for a given `queueId`.
//..
//  MQTP::EventFn eventCbCreator(int queueId)
//  {
//      return bdlf::BindUtil::bind(&eventCb, bdlf::PlaceHolders::_1);
//  }
//..
//
// Now, we're ready to create a thread pool and the MQTP using it to process
// our messages.
//..
//  bdlmt::ThreadPool threadPool(
//                            bslmt::ThreadAttributes(),        // default
//                            3,                                // minThreads
//                            3,                                // maxThreads
//                            bsl::numeric_limits<int>::max()); // maxIdleTime
//  threadPool.start();
//
//  using namespace bdlf::PlaceHolders;
//  MQTP mfqtp(MQTP::Config(
//                        3,    // number of queues,
//                        &threadPool,
//                        bdlf::BindUtil::bind(&eventCbCreator, _1),
//                        bdlf::BindUtil::bind(&queueCreator, _1, _2)));
//  mfqtp.start();
//..
// Now we can attempt to enqueue some events on our queues.  Since we created
// three queues, valid queue indices are '0..2'.  For this simple example,
// we'll enqueue the integers '0', '1', and '2' on the corresponding queue, and
// then the integer '3' on all the queues.
//..
//  MQTP::EventSp event;
//  event.createInplace(allocator);
//  event->value() = 0;
//  mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 0);
//
//  MQTP::EventSp event;
//  event.createInplace(allocator);
//  event->value() = 1;
//  mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 1);
//
//  MQTP::EventSp event;
//  event.createInplace(allocator);
//  event->value() = 2;
//  mfqtp.enqueueEvent(bslmf::MovableRefUtil::move(event), 2);
//
//  MQTP::EventSp event;
//  event.createInplace(allocator);
//  event->value() = 3;
//  mfqtp.enqueueEventOnAllQueues(bslmf::MovableRefUtil::move(event));
//..
// Finally, we stop the MQTP, which will block until all queues are empty, and
// verify that each of the queues received the right messages.
//..
//  mfqtp.stop();
//
//  assert(queueContextMap[0].size() == 2);
//  assert(queueContextMap[0][0] == 0);
//  assert(queueContextMap[0][1] == 3);
//
//  assert(queueContextMap[1].size() == 2);
//  assert(queueContextMap[1][0] == 1);
//  assert(queueContextMap[1][1] == 3);
//
//  assert(queueContextMap[2].size() == 2);
//  assert(queueContextMap[2][0] == 2);
//  assert(queueContextMap[2][1] == 3);
//..

#include <bmqc_monitoredqueue_bdlccsingleconsumerqueue.h>
#include <bmqu_atomicgate.h>
#include <bmqu_printutil.h>

// BDE
#include <ball_log.h>
#include <bdlf_bind.h>
#include <bdlmt_eventscheduler.h>
#include <bdlmt_threadpool.h>
#include <bsl_functional.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslma_default.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bslmt_latch.h>
#include <bslmt_threadutil.h>
#include <bslmt_timedsemaphore.h>
#include <bsls_assert.h>
#include <bsls_keyword.h>
#include <bsls_performancehint.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {
namespace bmqc {

// ================================
// class MultiQueueThreadPoolConfig
// ================================

/// Configuration for a MultiQueueThreadPool
template <typename TYPE>
class MultiQueueThreadPoolConfig {
  private:
    // PRIVATE TYPES
    typedef TYPE                   Event;
    typedef bsl::shared_ptr<Event> EventSp;

    typedef MonitoredQueue<bdlcc::SingleConsumerQueue<EventSp> > Queue;

    /// Create the queue for the specified `queueId` using the specified
    /// `allocator`.
    typedef bsl::function<Queue*(int queueId, bslma::Allocator* allocator)>
        QueueCreatorFn;

    /// Callback invoked to process the specified `event`.
    typedef bsl::function<void(const EventSp& event)> EventFn;

    /// Create the event callback for the specified `queueId` and the
    /// specified `lastProcessingStartTime` atomic pointer used to track
    /// the processing start time of the last event for stuck detection.
    typedef bsl::function<EventFn(int                queueId,
                                  bsls::AtomicInt64* lastProcessingStartTime)>
        EventFnCreatorFn;

    // FRIENDS
    template <typename T>
    friend class MultiQueueThreadPool;

  private:
    // DATA
    /// Number of monitored single consumer queues
    const int d_numQueues;

    /// Thread pool to use (held, not owned)
    bdlmt::ThreadPool* d_threadPool_p;

    /// Optional Event Scheduler used to enqueue items on the appropriate
    /// queue at the requested time.
    bdlmt::EventScheduler* d_eventScheduler_p;

    EventFnCreatorFn d_eventCallbackCreatorFn;

    QueueCreatorFn d_queueCreatorFn;

    bsl::string d_name;

    bsl::string d_monitorAlarmString;

    bsls::TimeInterval d_monitorAlarmTimeout;

    bsls::TimeInterval d_monitorWarningTimeout;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(MultiQueueThreadPoolConfig,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create a `bmqc::MultiQueueThreadPoolConfig` for a
    /// MultiQueueThreadPool with the specified `numQueues` number of queues
    /// and using `numQueues` threads from the specified `threadPool` to
    /// exclusively process events.  Use the specified `eventCallback` to
    /// process events, the specified `queueCreator` to create the queues,
    /// and the optionally specified `objectCreator` and `objectResetter` to
    /// create and reset objects of the parameterized `TYPE`.
    explicit MultiQueueThreadPoolConfig(
        int                     numQueues,
        bdlmt::ThreadPool*      threadPool,
        const EventFnCreatorFn& eventCallbackCreator,
        const QueueCreatorFn&   queueCreator,
        bslma::Allocator*       basicAllocator = 0);

    /// Create a `bmqc::MultiQueueThreadPoolConfig` object having the same
    /// value as the specified `original` object.  Use the optionally
    /// specified `basicAllocator` to supply memory.
    MultiQueueThreadPoolConfig(const MultiQueueThreadPoolConfig& other,
                               bslma::Allocator* basicAllocator = 0);

    // MANIPULATORS

    /// Set the event scheduler to be used by the MQTP to the specified
    /// `eventScheduler`.  The scheduler is only necessary only if events
    /// need to be scheduled to be executed at some future point.  If an
    /// event scheduler wasn't provided for this case, those events will
    /// always be enqueued immediately.  Return a reference offering
    /// modifiable access to this object.
    MultiQueueThreadPoolConfig<TYPE>&
    setEventScheduler(bdlmt::EventScheduler* eventScheduler);

    /// Set the name of the MQTP to the specified `name` and return a
    /// reference offering modifiable access to this object.
    MultiQueueThreadPoolConfig<TYPE>& setName(bslstl::StringRef name);

    /// Monitor the queues of the MQTP to make sure events can pass through
    /// each queue in at most `timeout` time, and print an error message
    /// with the specified `alarmString` if any of the queues is processing
    /// messages too slowly.  Return a reference offering modifiable access
    /// to this object.
    MultiQueueThreadPoolConfig<TYPE>&
    setMonitorAlarm(bslstl::StringRef         alarmString,
                    const bsls::TimeInterval& timeout);

    /// Set the warning interval `timeout` for stuck events.
    /// Return a reference offering modifiable access to this object.
    MultiQueueThreadPoolConfig<TYPE>&
    setMonitorWarningTimeout(const bsls::TimeInterval& timeout);
};

// ==========================
// class MultiQueueThreadPool
// ==========================

/// Set of queues of the parameterized QUEUE type processed by a number of
/// threads.
template <typename TYPE>
class MultiQueueThreadPool BSLS_KEYWORD_FINAL {
  public:
    // PUBLIC TYPES
    typedef MultiQueueThreadPool<TYPE>       ThisClass;
    typedef MultiQueueThreadPoolConfig<TYPE> Config;
    typedef TYPE                             Event;
    typedef bsl::shared_ptr<Event>           EventSp;
    typedef typename Config::Queue           Queue;
    typedef typename Config::QueueCreatorFn  QueueCreatorFn;
    typedef typename Config::EventFn         EventFn;

  private:
    // PRIVATE TYPES
    enum MonitorEventState {
        /// An event has been enqueued on the queue but the next
        /// `processMonitorEvents` hasn't been called yet
        e_MONITOR_PENDING,
        /// A monitor event has been processed by the queue
        e_MONITOR_PROCESSED,
        /// the queue hasn't processed its event in at least one timeout
        /// interval
        e_MONITOR_STUCK
    };

    struct QueueInfo {
        // PUBLIC DATA
        /// Pointer to the queue
        Queue* d_queue_p;

        /// Name of the queue
        bsl::string d_name;

        EventFn d_eventCallback;

        bsls::AtomicInt d_monitorState;

        /// A thread-safe reference counter for the queue processing loop.
        /// The loop will continue processing as long as this counter is
        /// greater than 0.  The rules for updating it are the following:
        /// (1) Always start with ref count = 1.
        /// (2) Increment when monitor event is enqueued to the queue.
        /// (3) Decrement when monitor event is processed by the queue.
        /// (4) Decrement when `stop()` is called, this gets rid of the
        ///     initial reference 1 from case (1).
        /// These rules allow to keep the queue processing loop working
        /// as long as there are any monitor events awaiting in the queue OR
        /// as long as `stop()` was not called.
        bsls::AtomicInt d_processQueueRefCount;

        /// A thread-safe timestamp in nanoseconds of the moment when the last
        /// event was popped from the queue and started processing. Can be 0 if
        /// the last element has been processed and the queue is empty.
        bsls::AtomicInt64 d_lastProcessingStartTime;

        /// A semaphore used to verify that a queue has stopped.
        bslmt::TimedSemaphore d_finished;

        bslmt::ThreadUtil::Id d_threadId;

        // TRAITS
        BSLMF_NESTED_TRAIT_DECLARATION(QueueInfo, bslma::UsesBslmaAllocator)

        // CREATORS
        explicit QueueInfo(bslma::Allocator* basicAllocator = 0)
        : d_queue_p(0)
        , d_name(basicAllocator)
        , d_eventCallback(bsl::allocator_arg, basicAllocator)
        , d_monitorState(e_MONITOR_PROCESSED)
        , d_processQueueRefCount(1)
        , d_lastProcessingStartTime(0)
        , d_finished(0, bsls::SystemClockType::e_MONOTONIC)
        , d_threadId(0)
        {
            // NOTHING
        }

      private:
        // NOT IMPLEMENTED
        QueueInfo(const QueueInfo&) BSLS_KEYWORD_DELETED;
        QueueInfo& operator=(const QueueInfo&) BSLS_KEYWORD_DELETED;
    };

    /// The thread functor.
    struct ProcessQueueJob {
        bslmt::Latch*              d_ready_p;
        ThisClass*                 d_pool_p;
        bsl::shared_ptr<QueueInfo> d_queueInfo_sp;

        explicit ProcessQueueJob(
            bslmt::Latch*                     ready_p,
            ThisClass*                        pool_p,
            const bsl::shared_ptr<QueueInfo>& queueInfo_sp)
        : d_ready_p(ready_p)
        , d_pool_p(pool_p)
        , d_queueInfo_sp(queueInfo_sp)
        {
            // PRECONDITIONS
            BSLS_ASSERT_SAFE(d_pool_p);
            BSLS_ASSERT_SAFE(d_queueInfo_sp);
            BSLS_ASSERT_SAFE(d_ready_p);
        }

        void operator()()
        {
            d_queueInfo_sp->d_threadId = bslmt::ThreadUtil::selfId();
            d_ready_p->arrive();
            d_ready_p = 0;

            d_pool_p->processQueue(*d_queueInfo_sp);
        }
    };

  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("BMQC.MULTIQUEUETHREADPOOL");

    // CLASS DATA
    /// The timeout for `timedWait` when stopping the queues
    static const int k_MAX_WAIT_SECONDS_AT_SHUTDOWN = 300;

    /// The period for the recurrently called function that controls event
    /// processing time
    static const double k_MONITORING_PERIOD_SEC;

    // DATA
    Config d_config;

    EventSp d_queueEmptyEvent_sp;

    bsl::vector<bsl::shared_ptr<QueueInfo> > d_queues;

    bool d_started;

    /// Guards `enqueueEvent` and `enqueueEventOnAllQueues`: open only while
    /// this MQTP is started.
    bmqu::GateKeeper d_enqueueGate;

    bdlmt::EventScheduler::RecurringEventHandle d_alarmMonitorEventHandle;
    bdlmt::EventScheduler::RecurringEventHandle d_warningMonitorEventHandle;

    bslma::Allocator* d_allocator_p;

    // PRIVATE MANIPULATORS

    /// Make sure each queue has processed its `monitor` event and enqueue
    /// another one on each queue.
    void processMonitorEvents();

    /// Check when each queue started processing its last event and report if
    /// processing is taking too long.
    void checkStuckEvents();

    /// Thread pool worker function.
    /// Pop and process events from the specified `info` queue
    /// until a `0` event is popped off.
    void processQueue(QueueInfo& info);

  private:
    // NOT IMPLEMENTED
    MultiQueueThreadPool(const MultiQueueThreadPool&) BSLS_KEYWORD_DELETED;
    MultiQueueThreadPool&
    operator=(const MultiQueueThreadPool&) BSLS_KEYWORD_DELETED;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(MultiQueueThreadPool,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create a `bmqc::MultiQueueThreadPool` with the specified `config`
    /// and the optionally specified `basicAllocator`.
    explicit MultiQueueThreadPool(const Config&     config,
                                  bslma::Allocator* basicAllocator = 0);

    ~MultiQueueThreadPool();

    // MANIPULATORS

    /// Create the queues and start processing events.  Return `0` on
    /// success or a negative value otherwise.  Does nothing and returns
    /// `-2` if this MQTP is already started.
    int start();

    /// @brief Stop processing events and destroy all queues.
    ///
    /// Events enqueued before this call are processed.  Any thread,
    /// including event callbacks, may call `enqueueEvent` and
    /// `enqueueEventOnAllQueues` while this method runs; such events may be
    /// dropped.  Fire assert if this MQTP has not been started.
    void stop();

    /// @brief Enqueue an event to the specified queue.
    /// @param event Event to enqueue.
    /// @param queueId Queue id of the destination queue for the event.
    /// @return 0 on success, non-zero on failure.  The event is dropped and
    ///         non-zero is returned if this MQTP is not started.
    /// NOTE: if the requested queue is full, this will block.
    int enqueueEvent(bslmf::MovableRef<EventSp> event, int queueId);

    /// @brief Enqueue an event to all queues.
    /// @param event Event to enqueue.
    /// @return 0 on success, non-zero on failure.  The event is dropped and
    ///         non-zero is returned if this MQTP is not started.
    /// NOTE: if the requested queue is full, this will block.
    int enqueueEventOnAllQueues(bslmf::MovableRef<EventSp> event);

    /// Block until all queues are empty.  Note that calling this only makes
    /// sense after making sure that no other threads can enqueue any new
    /// events on the MQTP.
    void waitUntilEmpty();

    // ACCESSORS

    /// Return `true` if this `MultiQueueThreadPool` has successfully
    /// started.
    bool isStarted() const;

    /// Return the number of queues specified at construction.
    int numQueues() const;

    /// Return the handle to the thread managing the specified `queueId`.
    /// The behavior is undefined unless this object was created in the
    /// exclusive mode.
    bslmt::ThreadUtil::Id queueThreadId(int queueId) const;

    bsls::Types::Int64 numElements(int queueId) const;

    bsl::string_view queueName(int queueId) const;
};

template <typename TYPE>
const double MultiQueueThreadPool<TYPE>::k_MONITORING_PERIOD_SEC = 5.0;

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// --------------------------------
// class MultiQueueThreadPoolConfig
// --------------------------------

// CREATORS
template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>::MultiQueueThreadPoolConfig(
    int                     numQueues,
    bdlmt::ThreadPool*      threadPool,
    const EventFnCreatorFn& eventCallbackCreator,
    const QueueCreatorFn&   queueCreator,
    bslma::Allocator*       basicAllocator)
: d_numQueues(numQueues)
, d_threadPool_p(threadPool)
, d_eventScheduler_p(0)
, d_eventCallbackCreatorFn(bsl::allocator_arg,
                           basicAllocator,
                           eventCallbackCreator)
, d_queueCreatorFn(bsl::allocator_arg, basicAllocator, queueCreator)
, d_name(basicAllocator)
, d_monitorAlarmString(basicAllocator)
, d_monitorAlarmTimeout()
, d_monitorWarningTimeout()
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(threadPool);
    BSLS_ASSERT_SAFE(threadPool->enabled());
}

template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>::MultiQueueThreadPoolConfig(
    const MultiQueueThreadPoolConfig& other,
    bslma::Allocator*                 basicAllocator)
: d_numQueues(other.d_numQueues)
, d_threadPool_p(other.d_threadPool_p)
, d_eventScheduler_p(other.d_eventScheduler_p)
, d_eventCallbackCreatorFn(bsl::allocator_arg,
                           basicAllocator,
                           other.d_eventCallbackCreatorFn)
, d_queueCreatorFn(bsl::allocator_arg, basicAllocator, other.d_queueCreatorFn)
, d_name(other.d_name, basicAllocator)
, d_monitorAlarmString(other.d_monitorAlarmString, basicAllocator)
, d_monitorAlarmTimeout(other.d_monitorAlarmTimeout)
, d_monitorWarningTimeout(other.d_monitorWarningTimeout)
{
    // NOTHING
}

template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>&
MultiQueueThreadPoolConfig<TYPE>::setEventScheduler(
    bdlmt::EventScheduler* eventScheduler)
{
    d_eventScheduler_p = eventScheduler;
    return *this;
}

template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>&
MultiQueueThreadPoolConfig<TYPE>::setName(bslstl::StringRef name)
{
    d_name = name;
    return *this;
}

template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>&
MultiQueueThreadPoolConfig<TYPE>::setMonitorAlarm(
    bslstl::StringRef         alarmString,
    const bsls::TimeInterval& timeout)
{
    BSLS_ASSERT_SAFE(d_eventScheduler_p &&
                     "Cannot monitor queues if an event scheduler was not "
                     "provided");

    d_monitorAlarmString  = alarmString;
    d_monitorAlarmTimeout = timeout;

    return *this;
}

template <typename TYPE>
inline MultiQueueThreadPoolConfig<TYPE>&
MultiQueueThreadPoolConfig<TYPE>::setMonitorWarningTimeout(
    const bsls::TimeInterval& timeout)
{
    BSLS_ASSERT_SAFE(d_eventScheduler_p &&
                     "Cannot monitor queues if an event scheduler was not "
                     "provided");

    d_monitorWarningTimeout = timeout;

    return *this;
}

// --------------------------
// class MultiQueueThreadPool
// --------------------------

// PRIVATE MANIPULATORS
template <typename TYPE>
inline void MultiQueueThreadPool<TYPE>::processMonitorEvents()
{
    // Check each queue to make sure it has processed the last monitor event
    // (this will always succeed on the first iteration because of the way
    // QueueInfo is initialized)
    for (size_t i = 0; i < d_queues.size(); ++i) {
        QueueInfo& queue = *d_queues[i];

        const MonitorEventState prevState = static_cast<MonitorEventState>(
            queue.d_monitorState.testAndSwap(e_MONITOR_PROCESSED,
                                             e_MONITOR_PENDING));
        if (prevState == e_MONITOR_PENDING) {
            // The queue hasn't processed its event yet
            BALL_LOG_ERROR_BLOCK
            {
                BALL_LOG_OUTPUT_STREAM
                    << d_config.d_monitorAlarmString << " Queue '"
                    << queue.d_name << "' hasn't processed an event enqueued "
                    << bmqu::PrintUtil::prettyTimeInterval(
                           d_config.d_monitorAlarmTimeout.totalNanoseconds())
                    << " ago. Current queue size: "
                    << queue.d_queue_p->numElements();
            }

            queue.d_monitorState.testAndSwap(e_MONITOR_PENDING,
                                             e_MONITOR_STUCK);
        }
        else if (prevState == e_MONITOR_PROCESSED) {
            // Enqueue next monitor event

            queue.d_processQueueRefCount.addRelaxed(1);
            const int ret = queue.d_queue_p->tryPushBack(
                NULL /* monitor event */);
            if (ret != 0) {
                BALL_LOG_ERROR << d_config.d_monitorAlarmString
                               << " Couldn't enqueue monitor event on queue '"
                               << queue.d_name << "'.  Ret: " << ret;

                // Ensure that we try to enqueue again on next pass
                queue.d_monitorState = e_MONITOR_PROCESSED;

                // Event push failed, update the ref count:
                queue.d_processQueueRefCount.subtractRelaxed(1);
            }
        }

        // If the event was e_MONITOR_STUCK, we don't do anything until it's
        // processed
    }
}

template <typename TYPE>
inline void MultiQueueThreadPool<TYPE>::checkStuckEvents()
{
    const bsls::Types::Int64 now =
        bsls::SystemTime::nowMonotonicClock().totalNanoseconds();
    for (size_t i = 0; i < d_queues.size(); ++i) {
        const QueueInfo& queue = *d_queues[i];

        const bsls::Types::Int64 lastProcessingStartTime =
            queue.d_lastProcessingStartTime.load();
        if (lastProcessingStartTime != 0) {
            const bsls::Types::Int64 processingTime = now -
                                                      lastProcessingStartTime;
            if (processingTime >
                d_config.d_monitorWarningTimeout.totalNanoseconds()) {
                BALL_LOG_WARN
                    << "Queue '" << queue.d_name
                    << "' started processing an event "
                    << bmqu::PrintUtil::prettyTimeInterval(processingTime)
                    << " ago and still has not finished. Current queue size: "
                    << queue.d_queue_p->numElements();
            }
        }
    }
}

template <typename TYPE>
inline void MultiQueueThreadPool<TYPE>::processQueue(QueueInfo& info)
{
    while (true) {
        EventSp   event;
        const int popRet = info.d_queue_p->tryPopFront(&event);
        if (popRet != 0) {
            // Queue is empty
            info.d_eventCallback(d_queueEmptyEvent_sp);
            info.d_queue_p->popFront(&event);
        }

        if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(0 == event)) {
            BSLS_PERFORMANCEHINT_UNLIKELY_HINT;

            // Process monitor event
            if (0 == info.d_processQueueRefCount.subtractRelaxed(1)) {
                // 0 ref count means that:
                // - `stop()` was called: it released the initial reference.
                // - It is the last monitor event enqueued to the queue.
                // No need to process this event, it is time to return.
                // Note: it is possible that another monitor event will be
                //       enqueued right after the check is done, but it's okay.
                //       We will skip it with any remainder events on `stop()`.
                info.d_finished.post();
                return;  // RETURN
            }

            const MonitorEventState prevState = static_cast<MonitorEventState>(
                info.d_monitorState.swap(e_MONITOR_PROCESSED));
            if (prevState == e_MONITOR_STUCK) {
                // The queue was stuck, but is now back to normal
                BALL_LOG_INFO << "Queue '" << info.d_name << "' is back to "
                              << "work";
            }
            continue;  // CONTINUE
        }

        info.d_eventCallback(event);
    }
}

// CREATORS
template <typename TYPE>
inline MultiQueueThreadPool<TYPE>::MultiQueueThreadPool(
    const Config&     config,
    bslma::Allocator* basicAllocator)
: d_config(config, basicAllocator)
, d_queueEmptyEvent_sp(0, basicAllocator)
, d_queues(basicAllocator)
, d_started(false)
, d_enqueueGate()
, d_alarmMonitorEventHandle()
, d_warningMonitorEventHandle()
, d_allocator_p(bslma::Default::allocator(basicAllocator))
{
    // NOTHING
}

template <typename TYPE>
inline MultiQueueThreadPool<TYPE>::~MultiQueueThreadPool()
{
    BSLS_ASSERT_SAFE(!isStarted() && "'stop' must be explicitly called");
    // 'stop' must be explicitly called
}

// MANIPULATORS
template <typename TYPE>
inline int MultiQueueThreadPool<TYPE>::start()
{
    /// Enum for the various RC error categories
    enum RcEnum {
        rc_SUCCESS            = 0,
        rc_NOT_ENOUGH_THREADS = -1,
        rc_ALREADY_STARTED    = -2
    };

    if (isStarted()) {
        // MQTP has already been started
        return rc_ALREADY_STARTED;  // RETURN
    }

    // Verify threads availability
    const int numAvailableThreads =
        d_config.d_threadPool_p->maxThreads() -
        d_config.d_threadPool_p->numActiveThreads();
    if (numAvailableThreads < d_config.d_numQueues) {
        // Not enough threads for exclusive use
        return rc_NOT_ENOUGH_THREADS;  // RETURN
    }

    // Create the queues
    d_queues.resize(d_config.d_numQueues);
    for (size_t i = 0; i < d_queues.size(); ++i) {
        d_queues[i] = bsl::allocate_shared<QueueInfo>(d_allocator_p);

        QueueInfo& queue = *d_queues[i];

        // Generate a name for the queue
        bsl::string name(d_allocator_p);
        if (!d_config.d_name.empty()) {
            name += d_config.d_name;
            name += " ";
        }
        name += "Queue ";
        name += bsl::to_string(i);

        queue.d_name          = name;
        queue.d_queue_p       = d_config.d_queueCreatorFn(static_cast<int>(i),
                                                    d_allocator_p);
        queue.d_eventCallback = d_config.d_eventCallbackCreatorFn(
            static_cast<int>(i),
            &queue.d_lastProcessingStartTime);
    }

    BSLS_ASSERT_SAFE(d_config.d_threadPool_p->enabled());

    // Set up threads and wait until all have started
    bslmt::Latch latch(d_config.d_numQueues);
    for (size_t i = 0; i < d_queues.size(); ++i) {
        BSLA_MAYBE_UNUSED const int rc = d_config.d_threadPool_p->enqueueJob(
            ThisClass::ProcessQueueJob(&latch, this, d_queues[i]));
        BSLS_ASSERT_SAFE(rc == 0);
    }
    latch.wait();

    // See if we have to start monitoring job
    if (d_config.d_eventScheduler_p) {
        if (d_config.d_monitorAlarmTimeout != bsls::TimeInterval()) {
            d_config.d_eventScheduler_p->scheduleRecurringEvent(
                &d_alarmMonitorEventHandle,
                d_config.d_monitorAlarmTimeout,
                bdlf::BindUtil::bind(&ThisClass::processMonitorEvents, this));
        }
        if (d_config.d_monitorWarningTimeout != bsls::TimeInterval()) {
            d_config.d_eventScheduler_p->scheduleRecurringEvent(
                &d_warningMonitorEventHandle,
                bsls::TimeInterval(k_MONITORING_PERIOD_SEC),
                bdlf::BindUtil::bind(&ThisClass::checkStuckEvents, this));
        }
    }

    d_started = true;
    d_enqueueGate.open();

    return rc_SUCCESS;
}

template <typename TYPE>
inline void MultiQueueThreadPool<TYPE>::stop()
{
    BSLS_ASSERT_SAFE(isStarted() && "MQTP has not been started");

    d_started = false;
    d_enqueueGate.close();

    if (d_config.d_eventScheduler_p) {
        d_config.d_eventScheduler_p->cancelEventAndWait(
            &d_alarmMonitorEventHandle);
        d_config.d_eventScheduler_p->cancelEventAndWait(
            &d_warningMonitorEventHandle);
    }

    // Signal all queues to stop.
    for (size_t i = 0; i < d_queues.size(); ++i) {
        QueueInfo& info = *d_queues[i];

        // According to `d_processQueueRefCount` usage contract,
        // we have to apply the following updates here:
        // (1) Since we enqueue the next monitor event to the queue:
        //     `info.d_processQueueRefCount.addRelaxed(1);`
        // (2) Since we are getting rid of the initial reference:
        //     `info.d_processQueueRefCount.subtractRelaxed(1);`
        //
        // These two updates balance each other (+1 -1 = 0), so we can keep
        // the current value of `info.d_processQueueRefCount` unchanged.

        info.d_queue_p->pushBack(NULL /* monitor event */);
        // It is possible that something is enqueued to the queue between the
        // last monitor event and `disablePushBack()` call, this is expected.
        info.d_queue_p->disablePushBack();
    }

    // Wait for all queues to finish, then drain and delete.
    for (size_t i = 0; i < d_queues.size(); ++i) {
        QueueInfo& info = *d_queues[i];

        const bsls::TimeInterval timeout =
            bsls::SystemTime::nowMonotonicClock().addSeconds(
                k_MAX_WAIT_SECONDS_AT_SHUTDOWN);
        const int rc = info.d_finished.timedWait(timeout);
        if (0 != rc) {
            BALL_LOG_ERROR << "#MQTP_STOP_FAILURE MQTP failed to stop in "
                           << k_MAX_WAIT_SECONDS_AT_SHUTDOWN
                           << " seconds while shutting down the queue (" << i
                           << ", " << info.d_name << ", " << info.d_queue_p
                           << "), rc:  " << rc;
            BSLS_ASSERT_OPT(false && "#EXIT Failed to stop MQTP, exiting...");
        }
    }

    for (size_t i = 0; i < d_queues.size(); ++i) {
        QueueInfo& info = *d_queues[i];

        EventSp event;
        while (!info.d_queue_p->tryPopFront(&event)) {
            event.reset();
        }

        d_allocator_p->deleteObject(info.d_queue_p);
    }

    d_queues.clear();
}

template <typename TYPE>
inline int
MultiQueueThreadPool<TYPE>::enqueueEvent(bslmf::MovableRef<EventSp> event,
                                         int                        queueId)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(bslmf::MovableRefUtil::access(event));

    bmqu::GateKeeper::Status status(d_enqueueGate);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!status.isOpen())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BALL_LOG_ERROR << "MQTP '" << d_config.d_name
                       << "' is not started, dropping event for queue "
                       << queueId;
        return -1;  // RETURN
    }

    BSLS_ASSERT(0 <= queueId && queueId < numQueues());

    // [try to] Push back item
    return d_queues[queueId]->d_queue_p->pushBack(
        bslmf::MovableRefUtil::move(event));
}

template <typename TYPE>
inline int MultiQueueThreadPool<TYPE>::enqueueEventOnAllQueues(
    bslmf::MovableRef<EventSp> event)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(bslmf::MovableRefUtil::access(event));

    bmqu::GateKeeper::Status status(d_enqueueGate);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!status.isOpen())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BALL_LOG_ERROR << "MQTP '" << d_config.d_name
                       << "' is not started, dropping event for all queues";
        return -1;  // RETURN
    }

    EventSp eventObj(bslmf::MovableRefUtil::move(event));

    // Enqueue on each selected queue
    int lastError = 0;
    for (size_t queueIdx = 0; queueIdx < d_queues.size(); ++queueIdx) {
        // [try to] Push back item
        const int pushRet = d_queues[queueIdx]->d_queue_p->pushBack(eventObj);

        if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(0 != pushRet)) {
            BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
            lastError = pushRet;
        }
    }

    return lastError;
}

template <typename TYPE>
inline void MultiQueueThreadPool<TYPE>::waitUntilEmpty()
{
    bool fullPass = false;
    while (!fullPass) {
        fullPass = true;
        for (size_t i = 0; i < d_queues.size(); ++i) {
            while (!d_queues[i]->d_queue_p->isEmpty()) {
                bslmt::ThreadUtil::yield();
                fullPass = false;
            }
        }
    }
}

// ACCESSORS
template <typename TYPE>
inline bool MultiQueueThreadPool<TYPE>::isStarted() const
{
    return d_started;
}

template <typename TYPE>
inline int MultiQueueThreadPool<TYPE>::numQueues() const
{
    return static_cast<int>(d_queues.size());
}

template <typename TYPE>
inline bslmt::ThreadUtil::Id
MultiQueueThreadPool<TYPE>::queueThreadId(int queueId) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= queueId);
    BSLS_ASSERT_SAFE(queueId < numQueues());

    return d_queues[queueId]->d_threadId;
}

template <typename TYPE>
inline bsls::Types::Int64
MultiQueueThreadPool<TYPE>::numElements(int queueId) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= queueId);
    BSLS_ASSERT_SAFE(queueId < numQueues());
    BSLS_ASSERT_SAFE(d_queues[queueId]->d_queue_p);

    return d_queues[queueId]->d_queue_p->numElements();
}

template <typename TYPE>
inline bsl::string_view
MultiQueueThreadPool<TYPE>::queueName(int queueId) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= queueId);
    BSLS_ASSERT_SAFE(queueId < numQueues());
    BSLS_ASSERT_SAFE(d_queues[queueId]->d_queue_p);

    return d_queues[queueId]->d_name;
}

}  // close package namespace
}  // close enterprise namespace

#endif
