// Copyright 2021-2023 Bloomberg Finance L.P.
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

#include <mqbblp_rootqueueengine.h>

#include <mqbscm_version.h>
// MQB
#include <mqbblp_queueengineutil.h>
#include <mqbblp_queuehandle.h>
#include <mqbblp_queuehandlecatalog.h>
#include <mqbblp_queuestate.h>
#include <mqbblp_storagemanager.h>
#include <mqbcmd_humanprinter.h>
#include <mqbcmd_messages.h>
#include <mqbi_dispatcher.h>
#include <mqbi_storage.h>
#include <mqbs_filestoreprotocol.h>
#include <mqbs_replicatedstorage.h>
#include <mqbs_storageprintutil.h>
#include <mqbu_capacitymeter.h>

// BMQ
#include <bmqp_protocol.h>
#include <bmqp_protocolutil.h>
#include <bmqp_queueid.h>
#include <bmqp_queueutil.h>
#include <bmqp_routingconfigurationutils.h>
#include <bmqt_queueflags.h>
#include <bmqt_uri.h>

#include <bmqtsk_alarmlog.h>
#include <bmqu_memoutstream.h>
#include <bmqu_outstreamformatsaver.h>
#include <bmqu_time.h>

// BDE
#include <ball_logthrottle.h>
#include <bdlb_print.h>
#include <bdlb_scopeexit.h>
#include <bdlb_string.h>
#include <bdlt_currenttime.h>
#include <bdlt_epochutil.h>
#include <bdlt_timeunitratio.h>
#include <bsl_algorithm.h>
#include <bsl_functional.h>
#include <bsl_ios.h>
#include <bsl_iostream.h>
#include <bsl_iterator.h>
#include <bsl_limits.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslma_managedptr.h>
#include <bsls_assert.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {
namespace mqbblp {

namespace {

bool verifyConsumerInfo(const bmqp_ctrlmsg::ConsumerInfo& ci)
{
    if (ci.consumerPriority() == bmqp::Protocol::k_CONSUMER_PRIORITY_INVALID) {
        return ci.consumerPriorityCount() == 0;
    }
    else {
        return ci.consumerPriorityCount() > 0;
    }
}

bool verifyStreamParameters(const bmqp_ctrlmsg::StreamParameters& parameters)
{
    for (size_t i = 0; i < parameters.subscriptions().size(); ++i) {
        const bmqp_ctrlmsg::Subscription& s = parameters.subscriptions()[i];
        for (size_t n = 0; n < s.consumers().size(); ++n) {
            if (!verifyConsumerInfo(s.consumers()[n])) {
                return false;
            }
        }
    }
    return true;
}

const int k_MAX_INSTANT_MESSAGES = 10;
// Maximum messages logged with throttling in a short period of time.

const bsls::Types::Int64 k_NS_PER_MESSAGE =
    bdlt::TimeUnitRatio::k_NANOSECONDS_PER_MINUTE / k_MAX_INSTANT_MESSAGES;
// Time interval between messages logged with throttling.

const bsls::Types::Int64 k_FLOW_CONTROL_LOW_WATERMARK  = 10;
const bsls::Types::Int64 k_FLOW_CONTROL_MAX_RATE_LIMIT = 500000;
const unsigned int       k_FLOW_CONTROL_BATCH          = 100;

#define BMQ_LOGTHROTTLE_INFO                                                  \
    BALL_LOGTHROTTLE_INFO(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)           \
        << "[THROTTLED] "

#define BMQ_LOGTHROTTLE_WARN                                                  \
    BALL_LOGTHROTTLE_WARN(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)           \
        << "[THROTTLED] "

struct VirtualIterator : mqbblp::QueueEngineUtil_AppState::VirtualIterator {
    mqbi::StorageIterator*  d_start_p;
    const bmqt::MessageGUID d_stop;
    bool                    d_doAdvance;

    VirtualIterator(mqbi::StorageIterator* start, mqbi::StorageIterator* stop)
    : d_start_p(start)
    , d_stop((stop && !stop->atEnd()) ? stop->guid() : bmqt::MessageGUID())
    , d_doAdvance(false)
    {
        // PRECONDITIONS
        BSLS_ASSERT_SAFE(d_start_p);
    }
    ~VirtualIterator() BSLS_KEYWORD_OVERRIDE;
    const mqbi::StorageIterator* next() BSLS_KEYWORD_OVERRIDE;
};

const mqbi::StorageIterator* VirtualIterator::next()
{
    if (d_doAdvance) {
        d_start_p->advance();
    }
    else {
        d_doAdvance = true;
    }

    if (d_start_p->atEnd()) {
        return 0;
    }

    if (!d_stop.isUnset()) {
        if (d_start_p->guid() == d_stop) {
            return 0;
        }
    }

    return d_start_p;
}

VirtualIterator::~VirtualIterator()
{
    // `start` might keep a shared pointer to a memory mapped file area, and
    // this prevents file set from closing possibly for a very long time.
    // Make sure to invalidate any cached data within this iterator after use.
    // TODO: refactor iterators to remove cached data.
    d_start_p->clearCache();
}

void executeInQueueDispatcher(mqbi::Queue*                 queue,
                              const bsl::function<void()>& fn)
{
    BSLS_ASSERT_SAFE(queue);

    queue->dispatcher()->execute(fn, queue);
}

}  // close unnamed namespace

// ---------------------
// class RootQueueEngine
// ---------------------

// PRIVATE MANIPULATORS
void RootQueueEngine::deliverMessages(AppState* app)
{
    // executed by the *QUEUE DISPATCHER* thread
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    BSLS_ASSERT_SAFE(d_queueState_p->storage());

    if (!d_queueState_p->storage()->isLeader()) {
        // Self lost Raft leadership and the queue is local until
        // 'convertQueuesToRemote'.  Do not deliver.  This is to avoid pushing
        // the messages of the new leader, which this node applies as a
        // follower (duplicates).
        return;  // RETURN
    }

    if (!app->isAuthorized()) {
        return;  // RETURN
    }

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!app->hasConsumers())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(d_apps.find(app->appId()) != d_apps.end());

    bsls::TimeInterval delay;
    size_t             numMessages = app->processDeliveryLists(&delay,
                                                   d_realStorageIter_mp.get(),
                                                   d_queueState_p->storage());

    if (BSLS_PERFORMANCEHINT_PREDICT_LIKELY(0 ==
                                            app->numDeliverableRedelivery())) {
        if (!app->resumePoint().isUnset()) {
            // Position to the resumePoint
            bslma::ManagedPtr<mqbi::StorageIterator> start;

            if (d_queueState_p->storage()->getIterator(&start,
                                                       app->appKey(),
                                                       app->resumePoint()) !=
                mqbi::StorageResult::e_SUCCESS) {
                // The message is gone because of either GC or purge.
                // In either case, start at the beginning.
                // This code relies on TTL per Queue (Domain), not per message
                // - if 'resumePoint()' has exceeded the TTL, everything before
                // that had as well.
                start = d_queueState_p->storage()->getIterator(app->appKey());
            }
            // 'start' points at either the resume point (if found) or the
            // first unconfirmed message of the 'app' (if not found).

            VirtualIterator vi(start.get(), d_storageIter_mp.get());

            numMessages += app->catchUp(&delay, &vi);
        }
    }

    if (delay != bsls::TimeInterval()) {
        app->scheduleThrottle(
            bmqu::Time::nowMonotonicClock() + delay,
            bdlf::BindUtil::bind(&RootQueueEngine::deliverMessages,
                                 this,
                                 app));
    }

    if (BSLS_PERFORMANCEHINT_PREDICT_LIKELY(numMessages > 0)) {
        d_consumptionMonitor.onMessageSent(app->appId());
    }

    if (app->isReadyForDelivery()) {
        // If the 'app' has caught up with the queue data stream, need to
        // continue the delivery from the queue position in the stream.
        // Cannot rely on 'LocalQueue' calling 'afterNewMessage' since it turns
        // off 'd_hasNewMessages'.  Just call it explicitly.
        afterNewMessage();
    }
}

RootQueueEngine::Apps::iterator
RootQueueEngine::makeSubStream(const bsl::string&      appId,
                               const mqbu::StorageKey& appKey,
                               unsigned int            upstreamSubQueueId)
{
    AppStateSp app(new (*d_allocator_p)
                       AppState(d_queueState_p->queue(),
                                d_scheduler_p,
                                d_queueState_p->routingContext(),
                                upstreamSubQueueId,
                                appId,
                                appKey,
                                d_allocator_p),
                   d_allocator_p);

    bsl::pair<Apps::iterator, bool> rc = d_apps.emplace(appId, app);
    BSLS_ASSERT_SAFE(rc.second);

    // The App is authorized while the App virtual storage exists.  Otherwise,
    // 'registerStorage' authorizes the App.
    if (app->authorize()) {
        d_consumptionMonitor.registerSubStream(appId);
    }

    return rc.first;
}

void RootQueueEngine::eraseAppIfUnused(Apps::iterator iter)
{
    const AppStateSp app = iter->second;

    if (app->isDomainApp() || app->isAuthorized() ||
        d_queueState_p->consumerAndProducerCounts(iter->first).d_readCount) {
        return;  // RETURN
    }

    BALL_LOG_INFO << "Queue '" << d_queueState_p->uri() << "' removing App ["
                  << iter->first
                  << "]: not in the domain config, no virtual storage, no "
                  << "readers.";

    d_apps.erase(iter);

    // An App never opened has no upstream subQueueId and no entry in
    // 'd_subStreams'.
    if (app->upstreamSubQueueId() != bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID) {
        d_queueState_p->abandon(app->upstreamSubQueueId());
    }
}

bool RootQueueEngine::validate(unsigned int upstreamSubQueueId) const
{
    if (upstreamSubQueueId < d_queueState_p->subQueues().size()) {
        return d_queueState_p->subQueues()[upstreamSubQueueId];
    }
    else {
        return false;
    }
}

const RootQueueEngine::AppStateSp&
RootQueueEngine::subQueue(unsigned int upstreamSubQueueId) const
{
    BSLS_ASSERT_SAFE(validate(upstreamSubQueueId));

    return d_queueState_p->subQueues()[upstreamSubQueueId];
}

// CLASS METHODS
void RootQueueEngine::onHandleCreation(void* ptr, void* cookie)
{
    // executed by the *DISPATCHER* thread
    RootQueueEngine* engine      = static_cast<RootQueueEngine*>(ptr);
    const bool       hndlCreated = *static_cast<bool*>(cookie);
    QueueState*      qs          = engine->d_queueState_p;
    mqbi::Queue*     queue       = qs->queue();

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    queue->domain()->cluster()->onQueueHandleCreated(queue,
                                                     queue->uri(),
                                                     hndlCreated);
}

void RootQueueEngine::FanoutConfiguration::loadRoutingConfiguration(
    bmqp_ctrlmsg::RoutingConfiguration* config)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(config);
    BSLS_ASSERT_SAFE(bmqp::RoutingConfigurationUtils::isClear(*config));

    bmqp::RoutingConfigurationUtils::setHasMultipleSubStreams(config);
    bmqp::RoutingConfigurationUtils::setDeliverConsumerPriority(config);
}

void RootQueueEngine::PriorityConfiguration::loadRoutingConfiguration(
    bmqp_ctrlmsg::RoutingConfiguration* config)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(config);
    BSLS_ASSERT_SAFE(bmqp::RoutingConfigurationUtils::isClear(*config));

    bmqp::RoutingConfigurationUtils::setDeliverConsumerPriority(config);
}

void RootQueueEngine::BroadcastConfiguration::loadRoutingConfiguration(
    bmqp_ctrlmsg::RoutingConfiguration* config)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(config);
    BSLS_ASSERT_SAFE(bmqp::RoutingConfigurationUtils::isClear(*config));

    bmqp::RoutingConfigurationUtils::setDeliverAll(config);
    bmqp::RoutingConfigurationUtils::setAtMostOnce(config);
    bmqp::RoutingConfigurationUtils::setDeliverConsumerPriority(config);
}

// CREATORS
RootQueueEngine::RootQueueEngine(QueueState*             queueState,
                                 const mqbconfm::Domain& domainConfig,
                                 bslma::Allocator*       allocator)
: d_queueState_p(queueState)
, d_consumptionMonitor(
      queueState,
      bdlf::BindUtil::bind(&RootQueueEngine::haveUndeliveredCb,
                           this,
                           bdlf::PlaceHolders::_1,   // alarmTime_p
                           bdlf::PlaceHolders::_2,   // appId
                           bdlf::PlaceHolders::_3),  // now
      bdlf::BindUtil::bind(&RootQueueEngine::logAlarmCb,
                           this,
                           bdlf::PlaceHolders::_1,   // appId
                           bdlf::PlaceHolders::_2),  // oldestMsgIt
      allocator)
, d_apps(allocator)
, d_hasAppSubscriptions(false)
, d_isFanout(domainConfig.mode().isFanoutValue())
, d_scheduler_p(queueState->scheduler())
, d_miscWorkThreadPool_p(queueState->miscWorkThreadPool())
, d_appsDeliveryContext(d_queueState_p->queue(), allocator)
, d_flowController()
, d_flowControlEventHandle()
, d_flowControlTimerCb(
      bdlf::BindUtil::bindS(allocator,
                            &RootQueueEngine::onFlowControlTimer,
                            this))
, d_allocator_p(allocator)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p);
    BSLS_ASSERT_SAFE(d_queueState_p->queue());
    BSLS_ASSERT_SAFE(d_queueState_p->storage());
    BSLS_ASSERT_SAFE(
        d_queueState_p->queue()->domain()->cluster()->isClusterMember());

    d_throttledRejectMessageDump.initialize(
        1,
        15 * bdlt::TimeUnitRatio::k_NS_PER_S);
    // One maximum log per 15 seconds

    resetState();  // Just to ensure 'resetState' is doing what is expected,
                   // similarly to the constructor.
}

// MANIPULATORS
//   (virtual mqbi::QueueEngine)
int RootQueueEngine::configure(BSLA_MAYBE_UNUSED bool isReconfigure)
{
    enum RcEnum {
        // Return values
        /// No error
        rc_SUCCESS = 0,
        /// No Virtual Storage
        rc_APP_INITIALIZATION_ERROR = -1,
        /// Wrong expression
        rc_APP_SUBSCRIPTION_ERROR = -2,
        /// Wrong number of application subscriptions
        rc_APP_SUBSCRIPTIONS_ERROR = -3
    };

    // Populate map of appId to appKey for statically registered consumers
    size_t numApps = 0;

    bsl::shared_ptr<const mqbconfm::Domain> domainCfg = config();

    const bsl::vector<mqbconfm::Subscription>& subscriptions =
        domainCfg->subscriptions();
    d_hasAppSubscriptions = !subscriptions.empty();

    if (d_isFanout) {
        const bsl::vector<bsl::string>& cfgAppIds =
            domainCfg->mode().fanout().appIDs();
        for (numApps = 0; numApps < cfgAppIds.size(); ++numApps) {
            if (initializeAppId(cfgAppIds[numApps],
                                bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID)) {
                return rc_APP_INITIALIZATION_ERROR;  // RETURN
            }
        }
        for (unsigned int i = 0; i < subscriptions.size(); ++i) {
            Apps::iterator itApp = d_apps.find(subscriptions[i].appId());
            if (itApp != d_apps.end()) {
                int rc = itApp->second->setSubscription(
                    subscriptions[i].expression());

                if (rc != 0) {
                    bmqeval::ErrorType::Enum errorType =
                        static_cast<bmqeval::ErrorType::Enum>(rc);

                    BALL_LOG_ERROR
                        << "#QUEUE_CONFIGURE_FAILURE Queue '"
                        << d_queueState_p->queue()->description()
                        << "' failed to compile application subscription: '"
                        << subscriptions[i].expression().text()
                        << "' for the '" << itApp->first << "' app, rc: " << rc
                        << ", reason: '"
                        << bmqeval::ErrorType::toString(errorType) << "'";
                    return rc_APP_SUBSCRIPTION_ERROR;  // RETURN
                }
            }
            else {
                BALL_LOG_WARN << "Queue \""
                              << d_queueState_p->queue()->description()
                              << "' ignores application subscription: '"
                              << subscriptions[i].appId() << "'";
            }
        }
    }
    else {
        numApps = 1;
        if (initializeAppId(bmqp::ProtocolUtil::k_DEFAULT_APP_ID,
                            bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID)) {
            return rc_APP_INITIALIZATION_ERROR;  // RETURN
        }
        // TODO: what is application subscription "appId" for
        // priority/broadcast?
        if (subscriptions.size() > 1) {
            BALL_LOG_ERROR << "#QUEUE_CONFIGURE_FAILURE  Queue '"
                           << d_queueState_p->queue()->description()
                           << "' Cannot have more than 1 application "
                           << "subscription";

            return rc_APP_SUBSCRIPTIONS_ERROR;  // RETURN
        }

        Apps::iterator itApp = d_apps.begin();
        BSLS_ASSERT_SAFE(itApp != d_apps.end());

        int rc = 0;
        if (subscriptions.size() == 1) {
            rc = itApp->second->setSubscription(subscriptions[0].expression());
        }
        else {
            mqbconfm::Expression empty(d_allocator_p);
            rc = itApp->second->setSubscription(empty);
        }

        if (rc != 0) {
            bmqeval::ErrorType::Enum errorType =
                static_cast<bmqeval::ErrorType::Enum>(rc);

            BALL_LOG_ERROR << "#QUEUE_CONFIGURE_FAILURE Queue '"
                           << d_queueState_p->queue()->description()
                           << "' Failed to compile application subscription: '"
                           << subscriptions[0].expression().text()
                           << "', rc: " << rc << ", reason: '"
                           << bmqeval::ErrorType::toString(errorType) << "'";
            return rc_APP_SUBSCRIPTION_ERROR;  // RETURN
        }
    }

    if (!QueueEngineUtil::isBroadcastMode(d_queueState_p->queue())) {
        d_consumptionMonitor.setMaxIdleTime(domainCfg->maxIdleTime());
    }

    return rc_SUCCESS;
}

int RootQueueEngine::initializeAppId(const bsl::string& appId,
                                     unsigned int       upstreamSubQueueId)
{
    Apps::iterator iter = d_apps.find(appId);

    if (iter != d_apps.end()) {
        mqbconfm::Expression empty(d_allocator_p);
        iter->second->setSubscription(empty);
        iter->second->setDomainApp(true);

        // Don't reconfigure an AppId that is already registered.
        return 0;  // RETURN
    }

    iter = makeSubStream(appId,
                         mqbu::StorageKey::k_NULL_KEY,
                         upstreamSubQueueId);
    iter->second->setDomainApp(true);

    if (!iter->second->isAuthorized()) {
        // The App has no storage yet.  Not reachable from an open:
        // 'ClusterQueueHelper::createQueue' parks that until
        // 'StorageMonitor::registerQueue' reports every App of the queue
        // registered.  It is reachable from a replica becoming the primary:
        // 'ClusterQueueHelper::convertToLocal' calls the same 'registerQueue'
        // and converts without waiting on its result, so the App's
        // 'e_ADDITION' can still be uncommitted here.  It is also reachable
        // from a domain reconfigure adding the App.  'registerStorage'
        // authorizes the App once its virtual storage appears, and until then
        // the App routes nothing.
        BALL_LOG_INFO << "No virtual storage (yet) for AppId '" << appId
                      << "', queue: '"
                      << d_queueState_p->queue()->description()
                      << "'; the App stays unauthorized until its storage is "
                      << "registered.";
    }
    else {
        const mqbu::StorageKey& appKey = iter->second->appKey();

        const bsls::Types::Int64 appNumMessages =
            d_queueState_p->storage()->numMessages(appKey);
        const bsls::Types::Int64 appNumBytes =
            d_queueState_p->storage()->numBytes(appKey);

        d_queueState_p->queue()->stats()->setOutstandingData(appNumMessages,
                                                             appNumBytes,
                                                             appId);
        BALL_LOG_INFO << "Set outstanding data for appId[" << appId
                      << "], queue [" << d_queueState_p->uri() << "]: ("
                      << appNumMessages << " msgs, " << appNumBytes
                      << " bytes)";

        BALL_LOG_INFO << "Found virtual storage for appId [" << appId
                      << "], queue [" << d_queueState_p->uri() << "], appKey ["
                      << appKey << "], ordinal [" << iter->second->ordinal()
                      << "]";
    }

    return 0;
}

void RootQueueEngine::close()
{
    d_scheduler_p->cancelEventAndWait(&d_flowControlEventHandle);

    d_consumptionMonitor.reset();
}

void RootQueueEngine::resetStorage()
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    // Both iterators hold a position inside the storage they were built over,
    // so a replacement leaves them reading an object that receives no further
    // records.  The Apps and their routing survive: only the storage under
    // them changed.  See 'mqbi::QueueEngine::resetStorage'.
    //
    // A primary does not install snapshots, so this is here for the interface
    // rather than for a path that runs today.
    d_storageIter_mp = d_queueState_p->storage()->getIterator(
        mqbu::StorageKey::k_NULL_KEY);
    d_realStorageIter_mp = d_queueState_p->storage()->getIterator(
        mqbu::StorageKey::k_NULL_KEY);
}

void RootQueueEngine::resetState(bool isShuttingDown)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    close();

    for (Apps::iterator it = d_apps.begin(); it != d_apps.end(); ++it) {
        it->second->undoRouting();
        it->second->routing()->reset();
    }

    if (!isShuttingDown) {
        d_apps.clear();
        resetStorage();

        if (!d_storageIter_mp->atEnd()) {
            BALL_LOG_INFO << "Queue [" << d_queueState_p->uri()
                          << "] starting at " << d_storageIter_mp->guid();
        }
    }
}

void RootQueueEngine::rebuildAppRouting(const bsl::string& appId)
{
    Apps::iterator iter = d_apps.find(appId);
    BSLS_ASSERT_SAFE(iter != d_apps.end());

    const AppStateSp& app = iter->second;

    if (d_queueState_p->isAtMostOnce()) {
        // Attempt to deliver all data in the storage.  Otherwise, broadcast
        // data can get dropped if the configure response removes consumers.
        deliverMessages(app.get());
    }

    bmqu::MemOutStream errorStream(d_allocator_p);
    app->rebuildConsumers(iter->first.c_str(),
                          &errorStream,
                          d_queueState_p,
                          bsl::allocate_shared<Routers::AppContext>(
                              d_allocator_p,
                              &d_queueState_p->routingContext()));
    if (errorStream.length() > 0) {
        BALL_LOG_WARN << "#BMQ_SUBSCRIPTION_FAILURE for queue '"
                      << d_queueState_p->uri()
                      << "', error rebuilding routing: [ " << errorStream.str()
                      << " ]";
    }

    BALL_LOG_INFO << "Rebuilt active consumers of the highest "
                  << "priority for queue '"
                  << d_queueState_p->queue()->description() << "', appId = '"
                  << iter->first << "'. Now there are "
                  << app->routing()->priorityCount() << " consumers.";
}

int RootQueueEngine::rebuildInternalState(bsl::ostream& errorDescription)
{
    // This method is called when a node that previously was not the primary
    // for the queue becomes the primary node.  The node continues to use the
    // same queue handles for this queue, and it now needs to rebuild its
    // internal state to account for the transition from non-primary to
    // primary.

    if (d_apps.empty()) {
        BALL_LOG_ERROR
            << "#QUEUE_CONFIGURE_FAILURE "
            << "Engine must be configured before rebuilding internal state";
        errorDescription << "Engine must be configured before rebuilding"
                         << " internal state";
        return -1;  // RETURN
    }

    // Instead of rebuilding routing, adopt the existing state.
    // In any case, all previously assigned upstream subQueue ids and upstream
    // Subscription ids must stay the same.

    QueueState::SubQueues subQueues = d_queueState_p->subQueues();
    for (size_t i = 0; i < subQueues.size(); ++i) {
        AppStateSp& previous = subQueues[i];

        if (!previous) {
            continue;  // CONTINUE
        }
        Apps::iterator itApp              = d_apps.find(previous->appId());
        unsigned int   upstreamSubQueueId = previous->upstreamSubQueueId();

        if (itApp == d_apps.end()) {
            // This means that this is an unregistered appId.
            // Reasoning: 'd_apps' is populated in 'configure', which retrieves
            // the list of registered appIds from the domain config.
            // An unregistered appId won't exist in that config, and thus,
            // won't be part of 'd_apps'.  So we explicitly update 'd_apps'
            // with this appId with the similar logic that we execute when
            // invoking 'getHandle' with an unregistered appId.
            itApp = makeSubStream(previous->appId(),
                                  mqbu::StorageKey::k_NULL_KEY,
                                  bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID);
        }

        AppStateSp& app = itApp->second;
        app->routing()  = previous->routing();

        app->setUpstreamSubQueueId(upstreamSubQueueId);
        // Do not copy resumePoint.  New RootQueueEngine redelivers everything
        // unconfirmed; its iterator is at the beginning.
        // This relates to how RelayQueueEngine checks for duplicates; it could
        // limit the check to OOO PUSH messages only except the case when new
        // Primary redelivers everything.
        d_queueState_p->abandon(upstreamSubQueueId);
        d_queueState_p->adopt(app);
    }

    BALL_LOG_INFO << "Rebuilt internal state of queue engine for queue ["
                  << d_queueState_p->queue()->description() << "] having "
                  << d_apps.size() << " apps / substreams "
                  << "[handleParameters: "
                  << d_queueState_p->handleParameters()
                  << ", streamParameters: "
                  << d_queueState_p->subQueuesParameters() << "]";

    return 0;
}

mqbi::QueueHandle* RootQueueEngine::getHandle(
    const mqbi::OpenQueueConfirmationCookieSp&                context,
    const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>& clientContext,
    const bmqp_ctrlmsg::QueueHandleParameters&                handleParameters,
    unsigned int                                upstreamSubQueueId,
    const mqbi::QueueHandle::GetHandleCallback& callback)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(upstreamSubQueueId !=
                     bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID);

#define CALLBACK(CAT, RC, MSG, HAN)                                           \
    if (callback) {                                                           \
        bmqp_ctrlmsg::Status status(d_allocator_p);                           \
        status.category() = CAT;                                              \
        status.code()     = RC;                                               \
        status.message()  = MSG;                                              \
        callback(status, HAN);                                                \
    }

    bool handleCreated = false;

    // Create a proctor which will notify the cluster in its destructor
    // whether a new queue handle was created or not, so that cluster can keep
    // track of total handles created for a given queue.
    bslma::ManagedPtr<RootQueueEngine> proctor(this,                // ptr
                                               &handleCreated,      // cookie
                                               &onHandleCreation);  // deleter

    if (!bmqp::QueueUtil::isValid(handleParameters)) {
        CALLBACK(bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                 -1,
                 "Invalid handle parameters specified",
                 0);

        return 0;  // RETURN
    }

    if (!d_queueState_p->canMerge(handleParameters)) {
        CALLBACK(bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                 -1,
                 "Reached maximum read/write/admin counters for a queue",
                 0);
        return 0;  // RETURN
    }

    const bmqp_ctrlmsg::SubQueueIdInfo& subStreamInfo =
        bmqp::QueueUtil::extractSubQueueInfo(handleParameters);

    // Check num producer/consumer limits.  Note that this check is prone to
    // race during failover scenarios, these max producer/consumer config
    // fields should be used with caution (perhaps as a hint or soft-limit
    // instead of a hard limit).
    bmqu::MemOutStream errorDescription(d_allocator_p);
    if (!QueueEngineUtil::consumerAndProducerLimitsAreValid(
            d_queueState_p,
            errorDescription,
            handleParameters,
            subStreamInfo.appId())) {
        CALLBACK(bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
                 -1,
                 errorDescription.str(),
                 0);

        return 0;  // RETURN
    }

    if (d_isFanout) {
        if (bmqt::QueueFlagsUtil::isReader(handleParameters.flags()) &&
            bmqp::QueueUtil::isDefaultSubstream(subStreamInfo)) {
            // Fanout readers must have subQueueId info
            BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                           << "Reader of a fanout queue requires an appId to"
                           << " be specified. Queue '" << d_queueState_p->uri()
                           << "' , Specified handle params: "
                           << handleParameters << ", client '"
                           << clientContext->description() << "'"
                           << ", requesterId '" << clientContext->requesterId()
                           << "'.";

            CALLBACK(bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
                     -1,
                     "Reader of a fanout queue requires an appId to be"
                     " specified.",
                     0);

            return 0;  // RETURN
        }
    }
    else if (!bmqp::QueueUtil::isDefaultSubstream(subStreamInfo)) {
        // Priority should not use non-default id
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                       << "AppId should not be specified when opening a"
                       << " non-fanout queue '" << d_queueState_p->uri()
                       << "', specified handle params: " << handleParameters
                       << ", client '" << clientContext->description() << "'"
                       << ", requesterId '" << clientContext->requesterId()
                       << "'.";

        CALLBACK(bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
                 -1,
                 "AppId should not be specified when opening a non-fanout"
                 " queue",
                 0);

        return 0;  // RETURN
    }

    const bmqp::QueueId queueId =
        bmqp::QueueUtil::createQueueIdFromHandleParameters(handleParameters);
    mqbi::QueueHandle* queueHandle =
        d_queueState_p->handleCatalog().getHandleByRequester(*clientContext,
                                                             queueId.id());
    if (queueHandle) {
        // Already aware of this queueId from this client.

        bmqt::Uri             uri;
        bsl::string           error;
        BSLA_MAYBE_UNUSED int rc =
            bmqt::UriParser::parse(&uri, &error, handleParameters.uri());
        BSLS_ASSERT_SAFE(rc == 0);
        BSLS_ASSERT_SAFE(queueHandle->queue()->uri().asString() ==
                         queueHandle->queue()->uri().canonical());
        // Queue's 'uri' should always be the canonical uri
        if (queueHandle->queue()->uri().asString() != uri.canonical()) {
            BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                           << "Mismatched queue URIs for same queueId for a "
                           << "client. Rejecting open-queue request. client '"
                           << clientContext->description()
                           << "', requesterId '"
                           << clientContext->requesterId()
                           << "', queue handle ptr '" << queueHandle
                           << "'. Queue handle's URI '"
                           << queueHandle->queue()->uri()
                           << "', specified handle parameters: "
                           << handleParameters << ".";

            CALLBACK(bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                     -1,
                     "Queue URI mismatch for same queueId.",
                     0);

            return 0;  // RETURN
        }

        // Done with all validations; can change the state now.
        // Update the current handle parameters.
        bmqp_ctrlmsg::QueueHandleParameters currentHandleParameters =
            queueHandle->handleParameters();

        // Update current handle parameters
        bmqp::QueueUtil::mergeHandleParameters(&currentHandleParameters,
                                               handleParameters);

        // Update handle's queue parameters
        queueHandle->setHandleParameters(currentHandleParameters);

        BALL_LOG_INFO << "Reconfigured existing handle "
                      << "[client: " << clientContext->description()
                      << ", requesterId: " << clientContext->requesterId()
                      << ", queueId:" << queueId
                      << ", new handle parameters: " << currentHandleParameters
                      << "]";
    }
    else {
        // This is a new client, we need to create a new handle for it
        queueHandle = d_queueState_p->handleCatalog().createHandle(
            clientContext,
            handleParameters,
            d_queueState_p->stats().get());
        BSLS_ASSERT_SAFE(queueHandle && "handle creation failed");

        handleCreated = true;

        BALL_LOG_INFO << "Created new handle " << queueHandle
                      << " [client: " << clientContext->description()
                      << ", requesterId: " << clientContext->requesterId()
                      << ", queueId: " << queueId
                      << ", handle parameters: " << handleParameters << "].";
    }
    BSLS_ASSERT_SAFE(queueHandle != 0);

    // Done with all validations; can change the state now.
    if (handleParameters.readCount()) {
        // Ensure appId is authorized
        const bsl::string& appId = subStreamInfo.appId();
        Apps::iterator     iter  = d_apps.find(appId);

        if (iter == d_apps.end()) {
            BMQTSK_ALARMLOG_ALARM("FANOUT_UNREGISTERED_APPID")
                << "AppId '" << appId << "' is not authorized for queue '"
                << d_queueState_p->uri()
                << "' - please update the domain configuration to include "
                   "the appId to enable consumption."
                << BMQTSK_ALARMLOG_END;

            iter = makeSubStream(appId,
                                 mqbu::StorageKey::k_NULL_KEY,
                                 upstreamSubQueueId);
        }
        BSLS_ASSERT_SAFE(iter != d_apps.end());
        BSLS_ASSERT_SAFE(iter->first == subStreamInfo.appId());

        // Do not insert the handle to the AppState::d_consumers until
        // configureHandle (which specifies priority)

        // 'configure' creates the Apps without an id.  Give the App the id
        // 'ClusterQueueHelper' allocated for this appId.  This is to avoid an
        // App id other than the id in the Reopen request after the conversion
        // to remote.
        if (iter->second->upstreamSubQueueId() ==
            bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID) {
            iter->second->setUpstreamSubQueueId(upstreamSubQueueId);
        }
        BSLS_ASSERT_SAFE(iter->second->upstreamSubQueueId() ==
                         upstreamSubQueueId);

        d_queueState_p->adopt(iter->second);
        upstreamSubQueueId = iter->second->upstreamSubQueueId();
    }
    else {
        upstreamSubQueueId = bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID;
    }
    // else: do not create AppState for producer (but do register handle)

    // Update queue's aggregated parameters.
    d_queueState_p->add(handleParameters);

    // Handle's parameters must always be a subset of queue's aggregated handle
    // parameters
    BSLS_ASSERT_SAFE(
        bmqp::QueueUtil::isValidSubset(queueHandle->handleParameters(),
                                       d_queueState_p->handleParameters()));

    // Register substream
    mqbi::QueueHandle::SubStreams::const_iterator citSubStream =
        queueHandle->registerSubStream(
            subStreamInfo,
            upstreamSubQueueId,
            mqbi::QueueCounts(handleParameters.readCount(),
                              handleParameters.writeCount()));

    context->d_stats_sp = citSubStream->second.d_clientStats_sp;

    // Inform the requester of the success
    CALLBACK(bmqp_ctrlmsg::StatusCategory::E_SUCCESS, 0, "", queueHandle);

    return queueHandle;

#undef CALLBACK
}

void RootQueueEngine::configureHandle(
    mqbi::QueueHandle*                                 handle,
    const bmqp_ctrlmsg::StreamParameters&              streamParameters,
    const mqbi::QueueHandle::HandleConfiguredCallback& configuredCb)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(handle);

#define CONFIGURE_CB(CAT, RC, MSG, SPARAMS)                                   \
    if (configuredCb) {                                                       \
        bmqp_ctrlmsg::Status status;                                          \
        status.category() = CAT;                                              \
        status.code()     = RC;                                               \
        status.message()  = MSG;                                              \
        configuredCb(status, SPARAMS);                                        \
    }

    // Verify handle exists
    if (!d_queueState_p->handleCatalog().hasHandle(handle)) {
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                       << "Attempting to configure unknown handle. Queue '"
                       << d_queueState_p->uri()
                       << "', stream params: " << streamParameters
                       << ", handlePtr '" << handle << "'.";

        CONFIGURE_CB(bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
                     -1,
                     "Attempting to configure unknown handle.",
                     bmqp_ctrlmsg::StreamParameters());
        return;  // RETURN
    }

    const bsl::string& appId = streamParameters.appId();
    mqbi::QueueHandle::SubStreams::const_iterator it =
        handle->subStreamInfos().find(appId);
    if (it == handle->subStreamInfos().end()) {
        BALL_LOG_ERROR
            << "#CLIENT_IMPROPER_BEHAVIOR "
            << "Attempting to configure unknown App for the handle. "
            << "Queue '" << d_queueState_p->uri()
            << "', stream params: " << streamParameters << ", handlePtr '"
            << handle << "'.";

        CONFIGURE_CB(
            bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
            -1,
            "Attempting to configure unknown substream for the handle.",
            bmqp_ctrlmsg::StreamParameters());
        return;  // RETURN
    }

    const bmqp::QueueId queueId(handle->id(),
                                it->second.d_downstreamSubQueueId);

    BALL_LOG_INFO << "For queue [" << d_queueState_p->queue()->uri()
                  << "], appId: '" << appId << "'"
                  << ", configured handle " << handle
                  << " with queueId: " << queueId
                  << " with stream parameters: " << streamParameters;

    // Skip producer.  This should be optimized out.
    if (it->second.d_counts.d_readCount == 0) {
        CONFIGURE_CB(bmqp_ctrlmsg::StatusCategory::E_SUCCESS,
                     0,
                     "",
                     streamParameters);
        return;  // RETURN
    }

    handle->setStreamParameters(streamParameters);
    // Verify consumer priority validity
    // Note: 'consumerPriorityCount() == 0' means that handle is being
    // deconfigured, in this case priority expected to be invalid
    if (!verifyStreamParameters(streamParameters)) {
        BALL_LOG_ERROR
            << "#CLIENT_IMPROPER_BEHAVIOR "
            << "Attempting to configure stream with invalid priority. "
            << "Queue '" << d_queueState_p->uri()
            << "', stream params: " << streamParameters << ", handlePtr '"
            << handle << "'.";

        CONFIGURE_CB(bmqp_ctrlmsg::StatusCategory::E_UNKNOWN,
                     -1,
                     "Attempting to configure stream with invalid priority.",
                     bmqp_ctrlmsg::StreamParameters());
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(
        bmqt::QueueFlagsUtil::isReader(handle->handleParameters().flags()));

    rebuildAppRouting(appId);

    // Inform the requester of the success before attempting to deliver new
    // messages.
    CONFIGURE_CB(bmqp_ctrlmsg::StatusCategory::E_SUCCESS,
                 0,
                 "",
                 streamParameters);

    Apps::iterator iter = d_apps.find(appId);
    if (iter != d_apps.end()) {
        deliverMessages(iter->second.get());
    }
}

void RootQueueEngine::releaseHandle(
    mqbi::QueueHandle*                               handle,
    const bmqp_ctrlmsg::QueueHandleParameters&       handleParameters,
    bool                                             isFinal,
    const mqbi::QueueHandle::HandleReleasedCallback& releasedCb)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    QueueEngineUtil_ReleaseHandleProctor proctor(d_queueState_p,
                                                 isFinal,
                                                 releasedCb);

    if (!d_queueState_p->handleCatalog().hasHandle(handle)) {
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                       << "Attempting to release unknown handle. HandlePtr '"
                       << handle << "', queue '" << d_queueState_p->uri()
                       << "', specified handle params: " << handleParameters
                       << ", isFinal: " << bsl::boolalpha << isFinal << ".";

        return;  // RETURN
    }

    BALL_LOG_INFO << "RootQueueEngine::releaseHandle: HandlePtr '" << handle
                  << "', queue handle's URI '" << handle->queue()->uri()
                  << "', specified handle params: " << handleParameters
                  << ", isFinal: " << bsl::boolalpha << isFinal << ".";

    bmqt::Uri   uri;
    bsl::string error;
    int rc = bmqt::UriParser::parse(&uri, &error, handleParameters.uri());
    BSLS_ASSERT_OPT(rc == 0);
    if (handle->queue()->uri().asString() != uri.canonical()) {
        // This should not occur, because we explicitly check for queue URI
        // mismatch in the open-queue request, but adding an explicit 'if'
        // check anyways.

        BALL_LOG_ERROR
            << "#CLIENT_IMPROPER_BEHAVIOR "
            << "Attempting to release handle with queue URI mismatch. "
            << "HandlePtr '" << handle << "', queue handle's URI '"
            << handle->queue()->uri()
            << "', specified handle params: " << handleParameters << ".";

        return;  // RETURN
    }

    // Extract queueId (Id, subId)
    const bmqp_ctrlmsg::SubQueueIdInfo& subStreamInfo =
        bmqp::QueueUtil::extractSubQueueInfo(handleParameters);
    const bmqp::QueueId queueId(handleParameters.qId(), subStreamInfo.subId());

    // Validate 'handleParameters'.  If they are invalid, but 'isFinal' flag is
    // true, we still want to honor the 'isFinal' flag, and remove handle from
    // our catalog of handles.  But in order to do so, we need to "fix" the
    // specified invalid 'handleParameters'.  We do so by making a copy of
    // them, and initializing with with our view of the handle parameters, so
    // that any logic related to those parameters executed by us remains valid.
    bmqp_ctrlmsg::QueueHandleParameters effectiveHandleParam(handleParameters);

    if (!bmqp::QueueUtil::isValid(effectiveHandleParam) ||
        !bmqp::QueueUtil::isValidSubset(effectiveHandleParam,
                                        handle->handleParameters()) ||
        !bmqp::QueueUtil::isValidSubset(effectiveHandleParam,
                                        d_queueState_p->handleParameters())) {
        BALL_LOG_ERROR
            << "#CLIENT_IMPROPER_BEHAVIOR "
            << "For queue '" << d_queueState_p->uri() << "', invalid handle "
            << "parameters specified when  attempting to release a handle: "
            << effectiveHandleParam
            << ". Handle's current params: " << handle->handleParameters()
            << ", queue's aggregated params: "
            << d_queueState_p->handleParameters() << ". HandlePtr '" << handle
            << "', id: " << queueId.id()
            << ". 'isFinal' flag: " << bsl::boolalpha << isFinal << ".";
        if (!isFinal) {
            return;  // RETURN
        }

        // Update effective handle parameters with our view of the handle in
        // order to make their value sane.
        effectiveHandleParam = handle->handleParameters();
    }

    // After all of the above 'isValid*' checks, 'effectiveHandleParam' should
    // be a valid subset of the queue's aggregated handle parameters.  We are
    // basically trusting that self's view of handle parameters is correct.
    BSLS_ASSERT_SAFE(
        bmqp::QueueUtil::isValidSubset(effectiveHandleParam,
                                       d_queueState_p->handleParameters()));

    if (0 != proctor.releaseHandle(handle, effectiveHandleParam)) {
        // releaseHandleHelper logs the error.
        return;  // RETURN
    }

    // Determine and copy appropriate subStreams to release (either one or all)
    mqbi::QueueHandle::SubStreams subStreamInfosToRelease(d_allocator_p);

    if (proctor.result().hasNoHandleClients()) {
        // Handle is being fully released, meaning all subStreams should be
        // released

        // NOTE: In the case where 'isFinal' is true we rely on the subStream
        //       counts from the previous handle registrations to adjust the
        //       queue's cumulative values per appId.

        bsl::copy(handle->subStreamInfos().begin(),
                  handle->subStreamInfos().end(),
                  bsl::inserter(subStreamInfosToRelease,
                                subStreamInfosToRelease.begin()));
    }
    else {
        mqbi::QueueHandle::SubStreams::const_iterator itSubStream =
            handle->subStreamInfos().find(subStreamInfo.appId());
        BSLS_ASSERT_SAFE(itSubStream != handle->subStreamInfos().end());

        subStreamInfosToRelease.insert(*itSubStream).first->second.d_counts =
            mqbi::QueueCounts(effectiveHandleParam.readCount(),
                              effectiveHandleParam.writeCount());
    }
    // Release state of subStreams selected above
    for (mqbi::QueueHandle::SubStreams::const_iterator citer =
             subStreamInfosToRelease.begin();
         citer != subStreamInfosToRelease.end();
         ++citer) {
        bmqp_ctrlmsg::SubQueueIdInfo currSubStreamInfo;

        currSubStreamInfo.appId() = citer->first;
        currSubStreamInfo.subId() = citer->second.d_downstreamSubQueueId;

        bmqp_ctrlmsg::QueueHandleParameters copy(effectiveHandleParam);
        copy.subIdInfo().makeValue(currSubStreamInfo);

        copy.readCount()  = citer->second.d_counts.d_readCount;
        copy.writeCount() = citer->second.d_counts.d_writeCount;

        mqbi::QueueHandleReleaseResult result = proctor.releaseStream(copy);

        if (copy.readCount()) {
            Apps::iterator itApp = d_apps.find(citer->first);

            BSLS_ASSERT_SAFE(itApp != d_apps.end());

            AppStateSp app = itApp->second;

            BSLS_ASSERT_SAFE(itApp->first == app->appId());

            bool isConfigured = app->find(handle);

            if (result.hasNoHandleStreamConsumers()) {
                // No re-delivery attempts until entire handle stops consuming
                // (read count drops to zero).

                if (isConfigured) {
                    // The handle has a valid consumer priority, meaning that a
                    // downstream client is attempting to release the handle
                    // without having first configured it to have null
                    // streamParameters (i.e. invalid consumerPriority).
                    // This is expected in shutdown V2 where we minimize the
                    // number of requests.
                    BMQ_LOGTHROTTLE_INFO
                        << "For queue [" << d_queueState_p->uri() << "],  "
                        << "received a 'releaseHandle' for the handle [id: "
                        << handle->id() << ", clientPtr: " << handle->client()
                        << ", ptr: " << handle << "] without having first "
                        << "configured the handle to have null "
                        << "streamParameters. Handle's parameters are "
                        << "[handleParameters: " << handle->handleParameters()
                        << ", streamParameters: "
                        << citer->second.d_streamParameters
                        << "], and the parameters specified in this "
                        << "'releaseHandle' request are [handleParameters: "
                        << handleParameters << ", isFinal " << bsl::boolalpha
                        << isFinal << "]";

                    // We need to set null streamParameters on the handle so as
                    // to mimic the effects of a configureQueue with null
                    // streamParameters.
                    bmqp_ctrlmsg::StreamParameters nullStreamParams;
                    nullStreamParams.appId() = currSubStreamInfo.appId();

                    handle->setStreamParameters(nullStreamParams);
                    // Create new Routing from scratch using Subscription Ids
                    // from the old routing.
                    bsl::shared_ptr<Routers::AppContext> replacement(
                        bsl::allocate_shared<Routers::AppContext>(
                            d_allocator_p,
                            &d_queueState_p->routingContext()));

                    bmqu::MemOutStream errorStream(d_allocator_p);
                    app->rebuildConsumers(currSubStreamInfo.appId().c_str(),
                                          &errorStream,
                                          d_queueState_p,
                                          replacement);
                    if (errorStream.length() > 0) {
                        BALL_LOG_WARN
                            << "#BMQ_SUBSCRIPTION_FAILURE for queue '"
                            << d_queueState_p->uri()
                            << "', error rebuilding routing: [ "
                            << errorStream.str() << " ]";
                    }

                    BALL_LOG_INFO
                        << "Rebuilt active consumers of the "
                        << " highest priority for the queue '"
                        << d_queueState_p->queue()->description()
                        << "', appId = '" << currSubStreamInfo.appId()
                        << "'. Now there are " << app->consumers().size()
                        << " consumers.";

                    isConfigured = false;
                }
                // else configureHandle has not been called or the handle is
                // of too low priority

                // If lost read capacity, validate that handle is removed from
                // the set of consumers for the given appId
                BSLS_ASSERT_SAFE(!app->find(handle));

                if (result.isQueueStreamEmpty()) {
                    // There are no clients for this app in this queue (across
                    // all handles).  If we have unauthorized app, we remove it
                    // from 'configured' apps thus returning to the original
                    // state.  On the surface it results in alarm being
                    // (re)generated if the unauthorized app is used again
                    // after all previous clients are gone.
                    //
                    // Keep an unauthorized App whose appId is in the domain
                    // config ('isDomainApp').  This is to avoid
                    // 'registerStorage' ignoring the App once the App storage
                    // commits (a false 'FANOUT_UNREGISTERED_APPID' alarm on
                    // the next open, and the loss of the App subscription
                    // 'configure' set).
                    if (!app->isAuthorized() && !app->isDomainApp()) {
                        BALL_LOG_INFO
                            << "There are no more clients for the unauthorized"
                            << " appId [" << itApp->first
                            << "] and the appId was not registered with BMQ."
                            << "Removing this appId from queue engine since "
                            << "all clients have gone away.  The 'unregistered"
                            << "appId' warning will be raised again if a "
                            << "client for this appId opens the queue again.";

                        d_apps.erase(itApp);

                        d_queueState_p->abandon(app->upstreamSubQueueId());
                    }
                }
            }  // else there are app consumers on this handle

            // Make the re-delivery decision based on the number of configured
            // consumers, not the readCount, because the downstream may have
            // different readCount while waiting for response.  Downstream's
            // view has readCount <= upstream's readCount so downstream may
            // clear its state relying on the upstream re-delivering.
            // The number of configured consumers is more reliable.

            if (!isConfigured) {
                if (app->transferUnconfirmedMessages(handle,
                                                     currSubStreamInfo)) {
                    // There are potential consumers to redeliver to
                    deliverMessages(app.get());
                }
            }

        }  // else producer

        // Register/unregister both consumers and producers
        handle->unregisterSubStream(
            currSubStreamInfo,
            mqbi::QueueCounts(citer->second.d_counts.d_readCount,
                              citer->second.d_counts.d_writeCount),
            proctor.result().hasNoHandleClients());
    }

    // POSTCONDITION
    BSLS_ASSERT_SAFE(!proctor.result().hasNoHandleClients() ||
                     handle->subStreamInfos().size() == 0);
}

void RootQueueEngine::onHandleUsable(mqbi::QueueHandle* handle,
                                     unsigned int       upstreamSubscriptionId)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(handle);

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(
            !d_queueState_p->handleCatalog().hasHandle(handle))) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR "
                       << "Making unknown handle available.";
        BSLS_ASSERT_SAFE(false && "Making unknown handle available.");
        return;  // RETURN
    }

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!bmqt::QueueFlagsUtil::isReader(
            handle->handleParameters().flags()))) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        return;  // RETURN
    }

    // Before attempting to deliver any messages, flush the storage.
    d_queueState_p->queue()->storage()->flushStorage();

    unsigned int upstreamSubQueueId = 0;
    if (d_queueState_p->routingContext().onUsable(&upstreamSubQueueId,
                                                  upstreamSubscriptionId)) {
        const AppStateSp app = subQueue(upstreamSubQueueId);
        BSLS_ASSERT_SAFE(app);

        deliverMessages(app.get());
    }
}

void RootQueueEngine::afterNewMessage()
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    mqbi::Queue* queue = d_queueState_p->queue();
    BSLS_ASSERT_SAFE(queue);

    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    if (!d_queueState_p->storage()->isLeader()) {
        // See 'deliverMessages'.
        return;  // RETURN
    }

    mqbi::StorageIterator* storageIt = d_storageIter_mp.get();
    bsls::TimeInterval     now       = bsls::SystemTime::now(
        bsls::SystemClockType::e_MONOTONIC);
    updateFlowControl(now.totalMilliseconds());

    if (d_flowController.isFull()) {
        BMQ_LOGTHROTTLE_INFO
            << "Local queue: " << d_queueState_p->uri()
            << " throttling delivery "
            << (d_flowControlEventHandle ? "; has already started the timer."
                                         : "and starting the timer.");

        if (!d_flowControlEventHandle) {
            const bsls::TimeInterval timeout(1.0);

            // Our Schedule is of the type e_MONOTONIC,
            // see m_bmqbrkr::Task::Task.

            d_scheduler_p->scheduleEvent(
                &d_flowControlEventHandle,
                now + timeout,
                bdlf::BindUtil::bindS(d_allocator_p,
                                      executeInQueueDispatcher,
                                      queue,
                                      d_flowControlTimerCb));
        }

        // bypass the loop and go to the cleaning at the end.
        storageIt = 0;
    }

    // Deliver new messages to active (alive and capable to deliver) consumers

    bsls::Types::Int64 numMessages = queue->storage()->numMessages(
        mqbu::StorageKey::k_NULL_KEY);
    unsigned int batch = 0;

    while (d_appsDeliveryContext.reset(storageIt)) {
        // Assume, all Apps need to deliver (some may be at capacity)
        for (Apps::iterator iter = d_apps.begin(); iter != d_apps.end();
             ++iter) {
            AppStateSp& app = iter->second;

            if (d_appsDeliveryContext.processApp(*app,
                                                 app->ordinal(),
                                                 false)) {
                // Consider this message as sent out

                d_consumptionMonitor.onMessageSent(iter->first);

                // Report queue time metric per App
                // Report 'queue time' metric for all active appIds
                queue->stats()->onEvent(
                    mqbstat::QueueStatsDomain::EventType::e_QUEUE_TIME,
                    d_appsDeliveryContext.timeDelta(),
                    app->appId());
            }
        }
        const unsigned int numHits =
            d_queueState_p->routingContext().d_preader->numHits();

        if (!d_appsDeliveryContext.isEmpty()) {
            --numMessages;
            // Report 'queue time' metric for the entire queue
            queue->stats()
                ->onEvent<mqbstat::QueueStatsDomain::EventType::e_QUEUE_TIME>(
                    d_appsDeliveryContext.timeDelta());
        }
        d_appsDeliveryContext.deliverMessage();

        mqbu::FlowController::Watermark::Enum result = d_flowController.add(
            numHits);

        if (result == mqbu::FlowController::Watermark::e_STRICT) {
            BMQ_LOGTHROTTLE_INFO << "Local queue: " << d_queueState_p->uri()
                                 << " throttling delivery after overhead of "
                                 << numHits << " subscription operations.";

            d_appsDeliveryContext.reset(0);

            // break the loop and go to the cleaning at the end.
            storageIt = 0;
        }
        else if (result > mqbu::FlowController::Watermark::e_ZERO) {
            if (++batch >= k_FLOW_CONTROL_BATCH) {
                batch = 0;

                now = bsls::SystemTime::now(
                    bsls::SystemClockType::e_MONOTONIC);
                updateFlowControl(now.totalMilliseconds());
            }
        }
    }

    if (QueueEngineUtil::isBroadcastMode(queue)) {
        if (!d_storageIter_mp->atEnd()) {
            BMQTSK_ALARMLOG_ALARM("BCAST_SUBSCRIPTIONS")
                << "Local queue: " << d_queueState_p->uri() << " dropping "
                << numMessages
                << " bcast messages because of subscription overhead."
                << BMQTSK_ALARMLOG_END;
        }

        // Clear storage status
        BSLA_MAYBE_UNUSED mqbi::StorageResult::Enum rc =
            queue->storage()->removeAll(mqbu::StorageKey::k_NULL_KEY);

        // Intended to be used with 'InMemoryStorage'.  Since 'appKey' isn't
        //  used while calling 'removeAll()', it should always succeed.
        BSLS_ASSERT_SAFE(mqbi::StorageResult::e_SUCCESS == rc);

        d_storageIter_mp->reset();
    }
}

int RootQueueEngine::onConfirmMessage(mqbi::QueueHandle*       handle,
                                      const bmqt::MessageGUID& msgGUID,
                                      unsigned int             subQueueId)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(
        !QueueEngineUtil::isBroadcastMode(d_queueState_p->queue()) &&
        "confirm isn't expected for this queue");
    BSLS_ASSERT_SAFE(handle);

    enum RcEnum {
        // Value for the various RC error categories
        rc_ERROR               = -1,
        rc_NO_MORE_REFERENCES  = 0,
        rc_NON_ZERO_REFERENCES = 1
    };

    // Inform the 'app' that 'msgGUID' is about to be removed from its virtual
    // storage, so that app can advance its iterator etc if required.

    // TODO: handle missing SubQueue?
    QueueEngineUtil_AppState& app = *subQueue(subQueueId);

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!app.isAuthorized())) {
        // If an appId was dynamically unregistered, it is possible that the
        // client may still attempt at confirming outstanding messages, which
        // we need to guard against.
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        return rc_ERROR;  // RETURN
    }

    const mqbu::StorageKey& appKey = app.appKey();
    BSLS_ASSERT_SAFE(!appKey.isNull());

    // Release from storage
    mqbi::StorageResult::Enum rc = d_queueState_p->storage()->confirm(
        msgGUID,
        appKey,
        bdlt::EpochUtil::convertToTimeT64(bdlt::CurrentTime::utc()));

    app.tryCancelThrottle(handle, msgGUID);

    if (rc == mqbi::StorageResult::e_NON_ZERO_REFERENCES) {
        return rc_NON_ZERO_REFERENCES;  // RETURN
    }

    if (rc == mqbi::StorageResult::e_ZERO_REFERENCES) {
        beforeMessageRemoved(msgGUID);
        return rc_NO_MORE_REFERENCES;  // RETURN
    }

    BMQ_LOGTHROTTLE_INFO << "'" << d_queueState_p->queue()->description()
                         << "', appId = '" << app.appId()
                         << "' failed to release references upon CONFIRM "
                         << msgGUID
                         << "' [reason: " << mqbi::StorageResult::toAscii(rc)
                         << "]";

    // TBD: Handle return code for 'e_GUID_NOT_FOUND', 'e_APPKEY_NOT_FOUND',
    //      and (probably dramatically) 'e_WRITE_FAILURE'.

    BSLS_PERFORMANCEHINT_UNLIKELY_HINT;

    return rc_ERROR;
}

int RootQueueEngine::onRejectMessage(
    BSLA_MAYBE_UNUSED mqbi::QueueHandle* handle,
    const bmqt::MessageGUID&             msgGUID,
    unsigned int                         subQueueId)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(
        !QueueEngineUtil::isBroadcastMode(d_queueState_p->queue()) &&
        "reject isn't expected for this queue");
    BSLS_ASSERT_SAFE(handle);

    // TODO: handle missing SubQueue?
    QueueEngineUtil_AppState& app = *subQueue(subQueueId);

    const mqbu::StorageKey& appKey = app.appKey();

    BSLS_ASSERT_SAFE(!appKey.isNull());

    bslma::ManagedPtr<mqbi::StorageIterator> message;
    int                                      counter = 0;
    mqbi::StorageResult::Enum                storageRc =
        d_queueState_p->storage()->getIterator(&message, appKey, msgGUID);

    if (storageRc == mqbi::StorageResult::e_SUCCESS) {
        // Handle 'maxDeliveryAttempts' parameter reconfigure.
        // To do this, we need to take care of the following:
        //   1. Change the default 'maxDeliveryAttempts' in message storage
        // classes, so it is set as a default for any new message iterator.
        //   2. If possible, update the existing messages with the new value
        // of 'maxDeliveryAttempts'.
        // This code does the 2nd part.  We need this fix to be able to get rid
        // of poisonous messages already stored in a working cluster, without
        // bouncing off.
        //
        // We use the domain's 'maxDeliveryAttempts' as a baseline to compare
        // with each specific message's 'rdaInfo', and there might be a few
        // cases:
        // +=====================+===========+===============================+
        // | maxDeliveryAttempts | rdaInfo   | Action:                       |
        // +=====================+===========+===============================+
        // | Unlimited           | Unlimited | Do nothing (same value)       |
        // +---------------------+-----------+-------------------------------+
        // | Unlimited           | Limited   | Set 'rdaInfo' to unlimited    |
        // +---------------------+-----------+-------------------------------+
        // | Limited             | Unlimited | Set 'rdaInfo' to limited      |
        // |                     |           | 'maxDeliveryAttempts'         |
        // +---------------------+-----------+-------------------------------+
        // | Limited             | Limited   | Do nothing (not possible to   |
        // |                     |           | deduce what to do in general) |
        // +---------------------+-----------+-------------------------------+
        // So this code handles only the situation when we want to switch
        // 'rdaInfo' between limited and unlimited.
        //
        // See also: mqbblp_relayqueueengine
        // Note that RelayQueueEngine doesn't contain a similar code to fix
        // 'rdaInfo'.  This is because we work with an assumption that if we
        // have a poisonous message, all the consumers will crash anyway, so a
        // replica/proxy will free the corresponding handles, and all message
        // iterators will be recreated with the correct 'rdaInfo' received from
        // primary, if a new consumer connects to the replica/proxy.
        const int      maxDeliveryAttempts = config()->maxDeliveryAttempts();
        const bool     domainIsUnlimited   = (maxDeliveryAttempts == 0);
        bmqp::RdaInfo& rda = message->appMessageState(app.ordinal()).d_rdaInfo;

        if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(domainIsUnlimited !=
                                                  rda.isUnlimited())) {
            BSLS_PERFORMANCEHINT_UNLIKELY_HINT;

            BMQ_LOGTHROTTLE_WARN
                << "Mismatch between the message's RdaInfo " << rda
                << " and the domain's 'maxDeliveryAttempts' setting ["
                << maxDeliveryAttempts << "], updating message's RdaInfo";
            if (maxDeliveryAttempts > 0) {
                rda.setCounter(maxDeliveryAttempts);
            }
            else {
                rda.setUnlimited();
            }
        }

        counter = rda.counter();

        BMQ_LOGTHROTTLE_INFO << "Queue '" << d_queueState_p->uri()
                             << "' rejecting PUSH [GUID: '" << msgGUID
                             << "', appId: " << app.appId()
                             << ", subQueueId: " << app.upstreamSubQueueId()
                             << "] with the counter: [" << rda << "]";

        if (!rda.isUnlimited()) {
            BSLS_ASSERT_SAFE(counter);
            rda.setPotentiallyPoisonous(true);
            rda.setCounter(--counter);

            if (counter == 0) {
                storageRc = d_queueState_p->storage()->confirm(msgGUID,
                                                               appKey,
                                                               0ULL,
                                                               true);

                // Log the rejected message and raise an alarm, in a throttled
                // manner.
                if (d_throttledRejectMessageDump.requestPermission()) {
                    bsl::shared_ptr<const bdlbb::Blob> appData;
                    bsl::shared_ptr<bdlbb::Blob>       options;
                    mqbi::StorageMessageAttributes     attributes(false);
                    int retrievalRc = d_queueState_p->storage()->get(
                        &appData,
                        &options,
                        &attributes,
                        msgGUID);
                    BSLS_ASSERT_SAFE(retrievalRc == 0);
                    static_cast<void>(retrievalRc);
                    d_miscWorkThreadPool_p->enqueueJob(bdlf::BindUtil::bind(
                        &QueueEngineUtil::logRejectMessage,
                        msgGUID,
                        app.appId(),
                        app.upstreamSubQueueId(),
                        appData,
                        attributes,
                        d_queueState_p,
                        d_allocator_p));
                }
                d_queueState_p->stats()
                    ->onEvent<mqbstat::QueueStatsDomain::EventType::e_REJECT>(
                        1);

                // Lastly, if message reached a ref count of zero in the
                // storage (i.e., all appIds have confirmed the message),
                // delete it from the storage.

                if (mqbi::StorageResult::e_ZERO_REFERENCES == storageRc) {
                    // Since there are no references, there should be no app
                    // holding msgGUID and no need to call
                    // `beforeMessageRemoved`.
                    beforeMessageRemoved(msgGUID);
                    d_queueState_p->storage()->remove(msgGUID, 0);
                }
            }
        }
    }
    else {
        BMQ_LOGTHROTTLE_INFO
            << "Queue '" << d_queueState_p->uri()
            << "' got reject for an unknown message [GUID: '" << msgGUID
            << "', subQueueId: " << app.upstreamSubQueueId() << "]";
    }

    return counter;
}

void RootQueueEngine::beforeMessageRemoved(const bmqt::MessageGUID& msgGUID)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_storageIter_mp);

    if (!d_storageIter_mp->atEnd() && d_storageIter_mp->guid() == msgGUID) {
        d_storageIter_mp->advance();
    }
}

void RootQueueEngine::afterQueuePurged(const bsl::string&      appId,
                                       const mqbu::StorageKey& appKey)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    if (appKey.isNull()) {
        // 'mqbu::StorageKey::k_NULL_KEY' indicates the entire queue in which
        // case there must be 'bmqp::ProtocolUtil::k_NULL_APP_ID'

        BSLS_ASSERT_SAFE(appId == bmqp::ProtocolUtil::k_NULL_APP_ID);

        d_storageIter_mp->reset();

        return;  // RETURN
    }

    Apps::iterator iter = d_apps.find(appId);
    BSLS_ASSERT_SAFE(iter != d_apps.end());
    BSLS_ASSERT_SAFE(iter->first == appId);
    iter->second->clear();
}

void RootQueueEngine::afterPostMessage()
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    d_consumptionMonitor.onMessagePosted();
}

bsl::ostream&
RootQueueEngine::logAppSubscriptionInfo(bsl::ostream&      stream,
                                        const bsl::string& appId) const
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    // Get AppState by appKey.
    Apps::const_iterator cItApp = d_apps.find(appId);
    if (cItApp == d_apps.end()) {
        BALL_LOG_WARN << "No app found for appId: " << appId;
        stream << "\nSubscription info: no app found for appId: " << appId;
        return stream;  // RETURN
    }

    const AppStateSp& app = cItApp->second;
    return logAppSubscriptionInfo(stream, app);
}

bsl::ostream&
RootQueueEngine::logAppSubscriptionInfo(bsl::ostream&     stream,
                                        const AppStateSp& appState) const
{
    mqbi::Storage* const storage = d_queueState_p->storage();

    // Log un-delivered messages info
    stream << "\nFor appId: " << appState->appId() << "\n\n";
    stream << "Put aside list size: "
           << bmqu::PrintUtil::prettyNumber(static_cast<bsls::Types::Int64>(
                  appState->putAsideListSize()))
           << '\n';
    stream << "Redelivery list size: "
           << bmqu::PrintUtil::prettyNumber(static_cast<bsls::Types::Int64>(
                  appState->redeliveryListSize()))
           << '\n';
    stream << "Number of messages: "
           << bmqu::PrintUtil::prettyNumber(
                  storage->numMessages(appState->appKey()))
           << '\n';
    stream << "Number of bytes: "
           << bmqu::PrintUtil::prettyBytes(
                  storage->numBytes(appState->appKey()))
           << "\n\n";

    // Log consumer subscriptions
    mqbblp::Routers::QueueRoutingContext* routingContext_p =
        appState->routing()->d_queue_p;
    mqbcmd::Routing routing;
    routingContext_p->loadInternals(&routing);
    const bsl::vector<mqbcmd::SubscriptionGroup>& subscrGroups =
        routing.subscriptionGroups();
    if (!subscrGroups.empty()) {
        static const size_t k_EXPR_NUM_LIMIT = 10;

        stream << "Consumer subscription expressions: \n";

        size_t numEmpty   = 0;
        size_t numPrinted = 0;
        for (bsl::vector<mqbcmd::SubscriptionGroup>::const_iterator cIt =
                 subscrGroups.begin();
             cIt != subscrGroups.end();
             ++cIt) {
            if (cIt->expression().empty()) {
                ++numEmpty;
            }
            else if (numPrinted < k_EXPR_NUM_LIMIT) {
                stream << cIt->expression() << '\n';
                ++numPrinted;
            }
        }

        const size_t numNotPrinted = subscrGroups.size() - numEmpty -
                                     numPrinted;
        if (0 < numNotPrinted) {
            stream << "... and " << numNotPrinted << " more\n";
        }
        if (0 < numEmpty) {
            stream << "<Empty> x " << numEmpty << '\n';
        }
        stream << '\n';
    }

    // Log the first (oldest) message in a put aside list and its properties
    if (!appState->putAsideList().empty()) {
        bslma::ManagedPtr<mqbi::StorageIterator> storageIt_mp;
        mqbi::StorageResult::Enum                rc = storage->getIterator(
            &storageIt_mp,
            appState->appKey(),
            appState->putAsideList().first());
        if (rc == mqbi::StorageResult::e_SUCCESS) {
            // Log timestamp
            stream << "Oldest message in the 'Put aside' list:\n";
            mqbcmd::Result result;
            mqbs::StoragePrintUtil::listMessage(&result.makeMessage(),
                                                storage,
                                                *storageIt_mp);
            mqbcmd::HumanPrinter::print(stream, result);
            stream << '\n';
            // Log message properties
            const bsl::shared_ptr<const bdlbb::Blob>& appData =
                storageIt_mp->appData();
            const bmqp::MessagePropertiesInfo& logic =
                storageIt_mp->attributes().messagePropertiesInfo();
            bmqp::MessageProperties properties;
            int ret = properties.streamIn(*appData, logic.isExtended());
            if (!ret) {
                stream << "Message Properties: " << properties << '\n';
            }
            else {
                BALL_LOG_WARN << "Failed to streamIn MessageProperties, rc = "
                              << ret;
                stream << "Message Properties: Failed to acquire [rc: " << ret
                       << "]\n";
            }
        }
        else {
            BALL_LOG_WARN << "Failed to get storage iterator for GUID: "
                          << appState->putAsideList().first()
                          << ", rc = " << rc;
            stream << "'Put aside' list: Failed to acquire [rc: " << rc
                   << "]\n";
        }
    }

    return stream;
}

bslma::ManagedPtr<mqbi::StorageIterator>
RootQueueEngine::haveUndeliveredCb(bsls::TimeInterval*       alarmTime_p,
                                   const bsl::string&        appId,
                                   const bsls::TimeInterval& now) const
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());
    BSLS_ASSERT_SAFE(alarmTime_p);

    // Get AppState by appKey.
    Apps::const_iterator cItApp = d_apps.find(appId);
    BSLS_ASSERT_SAFE(cItApp != d_apps.end());

    const AppStateSp& app = cItApp->second;

    // Check if there are un-delivered messages
    bslma::ManagedPtr<mqbi::StorageIterator> headIt = head(app);

    if (headIt) {
        // Get the arrival time delta of the oldest un-delivered message.
        bsls::Types::Int64 arrivaTimelDelta = 0;
        mqbs::StorageUtil::loadArrivalTimeDelta(&arrivaTimelDelta,
                                                headIt->attributes());
        // Calculate alarm time
        const bsls::TimeInterval alarmTime =
            d_consumptionMonitor.calculateAlarmTime(arrivaTimelDelta, now);
        *alarmTime_p = alarmTime;
    }

    return headIt;
}

void RootQueueEngine::logAlarmCb(
    const bsl::string&                              appId,
    const bslma::ManagedPtr<mqbi::StorageIterator>& oldestMsgIt) const
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    // Get AppState by appKey.
    Apps::const_iterator cItApp = d_apps.find(appId);
    BSLS_ASSERT_SAFE(cItApp != d_apps.end());

    const AppStateSp& app = cItApp->second;

    // Logging alarm info
    bdlma::LocalSequentialAllocator<4096> localAllocator(d_allocator_p);

    bmqu::MemOutStream ss(&localAllocator);

    // Log app consumers queue handles info
    int idx          = 1;
    int numConsumers = 0;

    const QueueEngineUtil_AppState::Consumers& consumers = app->consumers();
    for (QueueEngineUtil_AppState::Consumers::const_iterator citConsumer =
             consumers.begin();
         citConsumer != consumers.end();
         ++citConsumer) {
        mqbi::QueueHandle* const queueHandle_p = citConsumer->first;

        const mqbi::QueueHandle::SubStreams& subStreamInfos =
            queueHandle_p->subStreamInfos();

        for (mqbi::QueueHandle::SubStreams::const_iterator citSubStreams =
                 subStreamInfos.begin();
             citSubStreams != subStreamInfos.end();
             ++citSubStreams) {
            numConsumers += citSubStreams->second.d_counts.d_readCount;

            const int level = 2, spacesPerLevel = 2;

            ss << "\n  " << idx++ << ". "
               << queueHandle_p->clientContext()->description()
               << bmqu::PrintUtil::newlineAndIndent(level, spacesPerLevel)
               << "Handle Parameters .....: "
               << queueHandle_p->handleParameters()
               << bmqu::PrintUtil::newlineAndIndent(level, spacesPerLevel)
               << "Number of unconfirmed messages .....: "
               << queueHandle_p->countUnconfirmed()
               << bmqu::PrintUtil::newlineAndIndent(level, spacesPerLevel)
               << "UnconfirmedMonitors ....:";

            const bsl::vector<const mqbu::ResourceUsageMonitor*> monitors =
                queueHandle_p->unconfirmedMonitors(app->appId());
            for (size_t i = 0; i < monitors.size(); ++i) {
                ss << "\n  " << *monitors[i];
            }
        }
    }

    bmqu::MemOutStream   out(&localAllocator);
    mqbi::Storage* const storage = d_queueState_p->storage();

    out << "Queue '" << d_queueState_p->uri();
    if (app->appId() != bmqp::ProtocolUtil::k_DEFAULT_APP_ID) {
        out << "?id=" << app->appId();
    }
    out << "' ";
    storage->capacityMeter()->printShortSummary(out);
    out << ", max idle time "
        << bmqu::PrintUtil::prettyTimeInterval(
               config()->maxIdleTime() *
               bdlt::TimeUnitRatio::k_NANOSECONDS_PER_SECOND)
        << " appears to be stuck. It currently has " << numConsumers
        << " consumers." << ss.str() << '\n';

    // Log un-delivered messages info
    logAppSubscriptionInfo(out, app);

    // Print the 10 oldest messages in the queue
    static const int k_NUM_MSGS = 10;
    const int        level = 0, spacesPerLevel = 2;

    out << bmqu::PrintUtil::newlineAndIndent(level, spacesPerLevel)
        << k_NUM_MSGS << " oldest messages in the queue:\n";

    mqbcmd::Result result;
    mqbs::StoragePrintUtil::listMessages(&result.makeQueueContents(),
                                         app->appId(),
                                         0,
                                         k_NUM_MSGS,
                                         storage);
    mqbcmd::HumanPrinter::print(out, result);

    // Print the current head of the queue
    out << bmqu::PrintUtil::newlineAndIndent(level, spacesPerLevel)
        << "Current head of the queue:\n";

    mqbs::StoragePrintUtil::listMessage(&result.makeMessage(),
                                        storage,
                                        *oldestMsgIt);

    mqbcmd::HumanPrinter::print(out, result);
    out << "\n";

    BMQTSK_ALARMLOG_ALARM("QUEUE_STUCK") << out.str() << BMQTSK_ALARMLOG_END;
}

void RootQueueEngine::updateFlowControl(bsls::Types::Int64 nowMs)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    mqbi::Queue* queue = d_queueState_p->queue();
    BSLS_ASSERT_SAFE(queue);

    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    if (d_flowController.isIdle()) {
        return;
    }

    // Provide time to the bucket algorithm.
    mqbi::Dispatcher* dispatcher = queue->dispatcher();

    bsls::Types::Int64 numEvents = dispatcher->numProcessorEvents(queue);

    d_flowController.update(nowMs, numEvents);

    const mqbu::FlowController::Config before = d_flowController.config();
    d_flowController.checkWatermark(k_FLOW_CONTROL_LOW_WATERMARK,
                                    k_FLOW_CONTROL_MAX_RATE_LIMIT);

    if (before != d_flowController.config()) {
        BMQ_LOGTHROTTLE_INFO
            << "Local queue: " << d_queueState_p->uri() << " is at "
            << numEvents
            << " dispatcher events and updates the throttling policy ["
            << d_flowController << "].";
    }
}

void RootQueueEngine::onFlowControlTimer()
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    BSLS_ASSERT_SAFE(d_flowControlEventHandle);

    d_flowControlEventHandle.release();
    afterNewMessage();
}

void RootQueueEngine::afterAppIdRegistered(
    const mqbi::Storage::AppInfos& addedAppIds)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    if (!d_isFanout) {
        BALL_LOG_ERROR << "RootQueueEngine::afterAppIdRegistered() should "
                       << "never be called for a non-Fanout queue: "
                       << d_queueState_p->uri();

        return;  // RETURN;
    }

    for (mqbi::Storage::AppInfos::const_iterator cit = addedAppIds.cbegin();
         cit != addedAppIds.cend();
         ++cit) {
        // We need to handle 2 scenarios here: a consumer with the specified
        // 'appId' may have already opened the queue, or otherwise.

        const bsl::string&      appId  = cit->first;
        const mqbu::StorageKey& appKey = cit->second;

        BSLS_ASSERT_SAFE(!appKey.isNull());

        Apps::const_iterator citApp = d_apps.find(appId);

        if (citApp == d_apps.end()) {
            // No consumer has opened the queue with 'appId'.

            citApp = makeSubStream(appId,
                                   appKey,
                                   bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID);
        }

        citApp->second->setDomainApp(true);

        // 'registerStorage' will update the authorization status of the App.
    }

    d_queueState_p->storageManager()->updateQueuePrimary(
        d_queueState_p->uri(),
        d_queueState_p->partitionId(),
        addedAppIds,
        mqbi::Storage::AppInfos());
}

void RootQueueEngine::afterAppIdUnregistered(
    const mqbi::Storage::AppInfos& removedAppIds)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    if (!d_isFanout) {
        BALL_LOG_ERROR << "Invalid queue type for unregistering appId."
                       << d_queueState_p->uri();

        return;  // RETURN
    }

    for (mqbi::Storage::AppInfos::const_iterator cit = removedAppIds.cbegin();
         cit != removedAppIds.cend();
         ++cit) {
        const bsl::string& appId = cit->first;

        Apps::iterator iter = d_apps.find(appId);
        BSLS_ASSERT_SAFE(iter != d_apps.end());

        // Keep the App authorized while the App virtual storage exists.
        // 'removeVirtualStorage' purges the storage and calls
        // 'unregisterStorage', which unauthorizes the App.
        iter->second->setDomainApp(false);

        eraseAppIfUnused(iter);
    }

    d_queueState_p->storageManager()->updateQueuePrimary(
        d_queueState_p->uri(),
        d_queueState_p->partitionId(),
        mqbi::Storage::AppInfos(),
        removedAppIds);
    // No need to log in case of failure because 'updateQueuePrimary' does it
    // (even in case of success FTM).
}

void RootQueueEngine::registerStorage(const bsl::string&      appId,
                                      const mqbu::StorageKey& appKey,
                                      unsigned int            appOrdinal)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    Apps::iterator iter = d_apps.find(appId);
    if (iter == d_apps.end()) {
        // An App the storage carries and the domain config does not.  Its
        // addition, or its move to a new ordinal by the deletion of another
        // App ('VirtualStorageCatalog::removeVirtualStorage'), can be applied
        // after this engine was configured without the App, as in
        // 'unregisterStorage'.  The domain config does not authorize the App,
        // so the App stays out of this engine.
        BMQ_LOGTHROTTLE_INFO
            << "Local queue: " << d_queueState_p->uri()
            << " (id: " << d_queueState_p->id()
            << ") ignoring storage of unknown [App Id: " << appId
            << ", key: " << appKey << ", ordinal: " << appOrdinal << "]";
        return;  // RETURN
    }

    AppState& app = *iter->second;

    if (app.isAuthorized()) {
        BSLS_ASSERT_SAFE(appKey == app.appKey());

        BMQ_LOGTHROTTLE_INFO << "Local queue: " << d_queueState_p->uri()
                             << " (id: " << d_queueState_p->id()
                             << ") changing [App Id: " << appId
                             << ", key: " << appKey
                             << ", ordinal: " << app.ordinal()
                             << "] to [ordinal: " << appOrdinal << "]";
    }
    else {
        BMQ_LOGTHROTTLE_INFO << "Local queue: " << d_queueState_p->uri()
                             << " (id: " << d_queueState_p->id()
                             << ") now has storage: [App Id: " << appId
                             << ", key: " << appKey
                             << ", ordinal: " << appOrdinal << "]";

        d_consumptionMonitor.registerSubStream(appId);
    }

    iter->second->authorize(appKey, appOrdinal);
}

void RootQueueEngine::unregisterStorage(
    const bsl::string&      appId,
    BSLA_MAYBE_UNUSED const mqbu::StorageKey& appKey,
    BSLA_MAYBE_UNUSED unsigned int            appOrdinal)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    Apps::iterator iter = d_apps.find(appId);
    if (iter == d_apps.end()) {
        // An App the storage carries and the domain config does not.
        // 'ClusterQueueHelper::convertToLocal' does not wait for the App's
        // deletion to commit, so the deletion can be applied after this
        // engine was configured without the App.  Nothing to unauthorize.
        BMQ_LOGTHROTTLE_INFO
            << "Local queue: " << d_queueState_p->uri()
            << " (id: " << d_queueState_p->id()
            << ") removing storage of unknown [App Id: " << appId
            << ", key: " << appKey << "]";
        return;  // RETURN
    }

    // 'd_consumptionMonitor' has the App sub-stream only while the App is
    // authorized.
    if (iter->second->isAuthorized()) {
        iter->second->unauthorize();

        d_consumptionMonitor.unregisterSubStream(appId);
    }

    eraseAppIfUnused(iter);
}

void RootQueueEngine::evaluateAppSubscriptions(
    const bmqp::PutHeader&                    putHeader,
    const bsl::shared_ptr<const bdlbb::Blob>& appData,
    const bmqp::MessagePropertiesInfo&        mpi)
{
    if (!d_hasAppSubscriptions) {
        // No-op if no application subscriptions configured
        return;  // RETURN
    }

    Routers::QueueRoutingContext& queue = d_queueState_p->routingContext();

    // 'setPropertiesReader' is done in 'QueueRoutingContext' ctor

    queue.d_preader->next(appData, mpi);

    bdlb::ScopeExitAny guard(
        bdlf::BindUtil::bind(&Routers::MessagePropertiesReader::clear,
                             queue.d_preader));

    d_queueState_p->storage()->selectForAutoConfirming(
        putHeader.messageGUID());

    for (Apps::iterator it = d_apps.begin(); it != d_apps.end(); ++it) {
        AppStateSp& app = it->second;
        if (!app->evaluateAppSubcription()) {
            d_queueState_p->storage()->autoConfirm(app->appKey());
        }
    }
}

bslma::ManagedPtr<mqbi::StorageIterator>
RootQueueEngine::head(const AppStateSp app) const
{
    bslma::ManagedPtr<mqbi::StorageIterator> out;

    // Try to get the oldest message iterator from the
    // redelivery list, put aside list, or resume point.
    if (!app->getOldestMessageIterator(&out)) {
        // No oldest message found, try d_storageIter_mp
        if (!d_storageIter_mp->atEnd()) {
            d_queueState_p->storage()->getIterator(&out,
                                                   app->appKey(),
                                                   d_storageIter_mp->guid());
        }
    }

    return out;
}

// ACCESSORS
//   (virtual mqbi::QueueEngine)
unsigned int RootQueueEngine::messageReferenceCount() const
{
    unsigned int refCount    = d_queueState_p->storage()->numVirtualStorages();
    unsigned int numNegative = d_queueState_p->storage()->numAutoConfirms();

    BSLS_ASSERT_SAFE(numNegative <= refCount);

    return refCount - numNegative;
}

void RootQueueEngine::loadInternals(mqbcmd::QueueEngine* out) const
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_queueState_p->queue()->inDispatcherThread());

    mqbcmd::FanoutQueueEngine& fanoutQueueEngine = out->makeFanout();
    // TODO: Implement in a way that makes sense

    bsl::shared_ptr<const mqbconfm::Domain> cfg = config();
    fanoutQueueEngine.mode()                    = cfg->mode().selectionName();
    fanoutQueueEngine.maxConsumers()            = cfg->maxConsumers();
    Apps& consumerStatesRef          = const_cast<Apps&>(d_apps);

    bsl::vector<mqbcmd::ConsumerState>& consumerStates =
        fanoutQueueEngine.consumerStates();
    consumerStates.reserve(consumerStatesRef.size());
    for (Apps::iterator iter = consumerStatesRef.begin(); iter != d_apps.end();
         ++iter) {
        consumerStates.resize(consumerStates.size() + 1);
        mqbcmd::ConsumerState& consumerState = consumerStates.back();
        consumerState.appId()                = iter->first;

        if (d_queueState_p->storage()->hasVirtualStorage(iter->first)) {
            const bool isAtEndOfStorage = iter->second->isAtEndOfStorage() &&
                                          d_storageIter_mp->atEnd();

            consumerState.isAtEndOfStorage().makeValue(isAtEndOfStorage);
            consumerState.status() = (!iter->second->hasConsumers()
                                          ? mqbcmd::ConsumerStatus::REGISTERED
                                          : mqbcmd::ConsumerStatus::ALIVE);
        }
        else {
            consumerState.status() = mqbcmd::ConsumerStatus::UNAUTHORIZED;
        }

        iter->second->loadInternals(&consumerState.appState());
    }

    d_queueState_p->routingContext().loadInternals(
        &fanoutQueueEngine.routing());
}

bool RootQueueEngine::hasHandle(const bsl::string& appId,
                                mqbi::QueueHandle* handle) const
{
    Apps::iterator iter = const_cast<RootQueueEngine*>(this)->d_apps.find(
        appId);

    return (iter != d_apps.end() && iter->second->find(handle));
}

}  // close package namespace
}  // close enterprise namespace
