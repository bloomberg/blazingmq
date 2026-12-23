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

#include <mqbblp_clusterqueuehelper.h>

#include <mqbscm_version.h>
/// Implementation Notes
///====================
//
/// ClusterOpenQueue (initial state)
///--------------------------------
// o Actors
//   [Y]: Proxy - [R]: Replica - [Rs]: All Replicas - [L]: Leader -
//   [P]: Primary
//   --u--> unicast | --b--> broadcast
// o Flow
//   [Y] --u--> [S] : OpenQueueRequest
//   [R] --u--> [L] : QueueLocate
//                     [L] :: assign queue to a partition
//   [L] --b--> [Rs]: QueueAssignment
//   [R] --u--> [P] : ClusterOpenQueue
//   [P] --b--> [Rs]: QueueCreation
//

// MQB
#include <mqbblp_queue.h>
#include <mqbblp_storagemanager.h>
#include <mqbc_clusterdata.h>
#include <mqbc_clusternodesession.h>
#include <mqbc_clusterutil.h>
#include <mqbcfg_brokerconfig.h>
#include <mqbcmd_messages.h>
#include <mqbi_dispatcher.h>
#include <mqbi_storage.h>
#include <mqbnet_cluster.h>
#include <mqbstat_domainstats.h>
#include <mqbu_exit.h>

// BMQ
#include <bmqimp_queuemanager.h>
#include <bmqp_conversionutil.h>
#include <bmqp_protocol.h>
#include <bmqp_protocolutil.h>
#include <bmqp_queueid.h>
#include <bmqp_queueutil.h>

#include <bmqtsk_alarmlog.h>
#include <bmqu_memoutstream.h>
#include <bmqu_outstreamformatsaver.h>
#include <bmqu_printutil.h>
#include <bmqu_time.h>

// BDE
#include <ball_logthrottle.h>
#include <ball_severity.h>
#include <bdlb_nullablevalue.h>
#include <bdlb_print.h>
#include <bdlb_scopeexit.h>
#include <bdlf_bind.h>
#include <bdlf_placeholder.h>
#include <bdlma_localsequentialallocator.h>
#include <bdlt_timeunitratio.h>
#include <bsl_algorithm.h>
#include <bsl_cstddef.h>
#include <bsl_cstdlib.h>  // for bsl::exit()
#include <bsl_cstring.h>
#include <bsl_ios.h>
#include <bsl_iostream.h>
#include <bsl_limits.h>
#include <bsla_annotations.h>
#include <bslma_allocator.h>
#include <bslma_default.h>
#include <bslma_managedptr.h>
#include <bslmf_allocatorargt.h>
#include <bslmf_assert.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {
namespace mqbblp {

namespace {

const char k_SELF_NODE_IS_STOPPING[] = "self node is stopping";

const int k_MAX_INSTANT_MESSAGES = 10;
// Maximum messages logged with throttling in a short period of time.

const bsls::Types::Int64 k_NS_PER_MESSAGE =
    bdlt::TimeUnitRatio::k_NANOSECONDS_PER_MINUTE / k_MAX_INSTANT_MESSAGES;
// Time interval between messages logged with throttling.

const int k_OPEN_QUEUE_RETRY_MS = 100;
// Delay before retrying an open-queue request the upstream refused with
// 'e_UNKNOWN_QUEUE' or 'e_NOT_PRIMARY'.

#define BMQ_LOGTHROTTLE_INFO                                                  \
    BALL_LOGTHROTTLE_INFO(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)           \
        << "[THROTTLED] "

#define BMQ_LOGTHROTTLE_WARN                                                  \
    BALL_LOGTHROTTLE_WARN(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)           \
        << "[THROTTLED] "

#define BMQ_LOGTHROTTLE_ERROR                                                 \
    BALL_LOGTHROTTLE_ERROR(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)          \
        << "[THROTTLED] "

/// Populate the specified `out` with the queueUriKey corresponding to the
/// specified `uri` for the specified `cluster`; that is the canonical URI.
/// The reason is that different queues with the same canonical URI are just
/// one unique queue (regardless of the `id`).
void createQueueUriKey(bmqt::Uri*        out,
                       const bmqt::Uri&  uri,
                       bslma::Allocator* allocator)
{
    bdlma::LocalSequentialAllocator<1024> localAllocator(allocator);
    bmqt::UriBuilder                      builder(&localAllocator);
    builder.setDomain(uri.domain()).setTier(uri.tier()).setQueue(uri.queue());

    // Since URI was valid, this should not fail !
    int rc = builder.uri(out);
    BSLS_ASSERT_OPT(rc == 0);
}

void afterAppIdRegisteredDispatched(
    mqbi::Queue*                                 queue,
    const mqbc::ClusterStateQueueInfo::AppInfos& appInfos)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    queue->queueEngine()->afterAppIdRegistered(appInfos);
}

void afterAppIdUnregisteredDispatched(
    mqbi::Queue*                                 queue,
    const mqbc::ClusterStateQueueInfo::AppInfos& appInfos)
{
    // executed by the *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    queue->queueEngine()->afterAppIdUnregistered(appInfos);
}

void handleHolderDummy(
    BSLA_MAYBE_UNUSED const bsl::shared_ptr<mqbi::QueueHandle>& handle)
{
    // executed by ONE of the *QUEUE* dispatcher threads

    BSLS_ASSERT_SAFE(handle->queue()->inDispatcherThread());
}

void countUnconfirmed(bsls::Types::Int64* result, mqbi::Queue* queue)
{
    *result += queue->countUnconfirmed();
}

template <typename T>
struct ConditionalAdvance {
    bool d_doAdvance;

    ConditionalAdvance()
    : d_doAdvance(true)
    {
        // NOTHING
    }

    void advance(T& x)
    {
        if (d_doAdvance) {
            ++x;
        }
        else {
            d_doAdvance = true;
        }
    }
    void release() { d_doAdvance = false; }
};

/// Return true if the specified `clientContext` is a peer node in the
/// cluster, and false if it is a client or a proxy broker.
bool isClusterPeer(const mqbi::QueueHandleRequesterContext& clientContext)
{
    return clientContext.identity().clientType() ==
               bmqp_ctrlmsg::ClientType::E_TCPBROKER &&
           !clientContext.identity().clusterName().empty() &&
           clientContext.identity().clusterNodeId() !=
               mqbnet::Cluster::k_INVALID_NODE_ID;
}

/// Return true if a refused queue assignment with the specified `status` can
/// be retried.  A new leader follows, and `onClusterLeader` requests the
/// assignment again.
bool isAssignmentRetryable(const bmqp_ctrlmsg::Status& status)
{
    return status.code() == mqbi::ClusterErrorCode::e_NOT_LEADER ||
           status.code() == mqbi::ClusterErrorCode::e_STOPPING;
}

/// Return true if the specified queue assignment `status` rejects the
/// assignment, and false if the assignment succeeded or can be retried.
bool isAssignmentRejected(const bmqp_ctrlmsg::Status& status)
{
    return status.category() == bmqp_ctrlmsg::StatusCategory::E_REFUSED &&
           !isAssignmentRetryable(status);
}

/// Reads the response to an OpenQueue or ReopenQueue request.  `canRetryNow`
/// implies `canRetry`, and `canRetry` implies not `isSuccess`.
class OpenQueueResponseReader {
  private:
    // DATA
    const bmqt::GenericResult::Enum d_result;

    /// See `canRetryNow`.
    bool d_canRetryNow;

    /// See `canRetry`.
    bool d_canRetry;

    /// See `isNotPrimary`.
    bool d_isNotPrimary;

  public:
    // CREATORS

    /// Create a reader of the response of the specified `request`, sent by
    /// a proxy if the specified `isRemote` is true, and by a cluster member
    /// otherwise.
    OpenQueueResponseReader(const bmqp::RequestManager::RequestSp& request,
                            bool                                   isRemote)
    : d_result(request->result())
    , d_canRetryNow(false)
    , d_canRetry(false)
    , d_isNotPrimary(false)
    {
        const int statusCode = request->statusCode();

        // A primary refuses a cluster member with 'e_NOT_PRIMARY' only after
        // losing primaryship, or for a request carrying an older leaseId, so
        // a new primary or leaseId follows.  A proxy has no such guarantee
        // for its active node.
        d_isNotPrimary = !isRemote && isRefused() &&
                         statusCode == mqbi::ClusterErrorCode::e_NOT_PRIMARY;

        if (isCanceled()) {
            // Canceled before the response: the active node is lost (proxy),
            // the upstream node is down (cluster member), the upstream or
            // self is stopping, or the primary changed
            // ('cancelOpenRequests').
            d_canRetryNow = statusCode ==
                                mqbi::ClusterErrorCode::e_ACTIVE_LOST ||
                            statusCode ==
                                mqbi::ClusterErrorCode::e_NODE_DOWN ||
                            statusCode == mqbi::ClusterErrorCode::e_STOPPING ||
                            statusCode ==
                                mqbi::ClusterErrorCode::e_NOT_PRIMARY;
        }
        else if (isRefused()) {
            d_canRetryNow = statusCode == mqbi::ClusterErrorCode::e_STOPPING;

            // The upstream refused the request because the upstream is (no
            // longer) the primary for the queue's partition, or is not aware
            // of the queue.  The queue may have been unassigned after the
            // request was sent, but before the upstream processed the
            // request.  The request can be sent again after a delay to the
            // currently known primary, even if that primary is the
            // responder: the responder may have been elected primary after
            // sending the response.  The delay is to avoid hammering an
            // upstream that keeps refusing (its view of the cluster state
            // lags, or has diverged), whose dispatcher thread is the one that
            // has to catch up.
            d_canRetry = statusCode == mqbi::ClusterErrorCode::e_NOT_PRIMARY ||
                         statusCode == mqbi::ClusterErrorCode::e_UNKNOWN_QUEUE;
        }

        d_canRetry = d_canRetry || d_canRetryNow;
    }

    // ACCESSORS

    /// Return true if the request succeeded.
    bool isSuccess() const
    {
        return d_result == bmqt::GenericResult::e_SUCCESS;
    }

    /// Return true if the request was canceled before the response, with
    /// any code.
    bool isCanceled() const
    {
        return d_result == bmqt::GenericResult::e_CANCELED;
    }

    /// Return true if the upstream refused the request, with any code.
    bool isRefused() const
    {
        return d_result == bmqt::GenericResult::e_REFUSED;
    }

    /// Return true if the request failed because the upstream is lost or is
    /// stopping.  Unless self is stopping, the request can be sent again
    /// right away to the current upstream, and otherwise when 'restoreState'
    /// runs for the new upstream.  The order of 'restoreState' and the
    /// response is not fixed.  If the upstream refused the request because
    /// the upstream is stopping, the current upstream must be different from
    /// the responder.
    bool canRetryNow() const { return d_canRetryNow; }

    /// Return true if the request can be sent again, right away
    /// (`canRetryNow`) or after a delay.
    bool canRetry() const { return d_canRetry; }

    /// Return true if self is a cluster member and the upstream refused the
    /// request because the upstream is no longer the primary.  Self receives
    /// a new primary, and 'restoreState' runs for the new primary.
    bool isNotPrimary() const { return d_isNotPrimary; }
};

}  // close unnamed namespace

// -------------------------------------------
// struct ClusterQueueHelper::OpenQueueContext
// -------------------------------------------

ClusterQueueHelper::OpenQueueContext::OpenQueueContext(
    mqbi::Domain*                                             domain,
    const bmqp_ctrlmsg::QueueHandleParameters&                handleParameters,
    const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>& clientContext,
    const mqbi::Cluster::OpenQueueCallback&                   callback)
: d_queueContext_p(0)
, d_domain_p(domain)
, d_handleParameters(handleParameters)
, d_upstreamSubQueueId(bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID)
, d_clientContext(clientContext)
, d_callback(callback)
{
    BSLS_ASSERT_SAFE(domain);
}

void ClusterQueueHelper::finishOpening(
    const OpenQueueContextSp&                  openQueueContext_sp,
    const bmqp_ctrlmsg::Status&                status,
    mqbi::QueueHandle*                         queueHandle,
    const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
    const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(openQueueContext_sp);
    BSLS_ASSERT_SAFE(openQueueContext_sp->d_queueContext_p);

    // First step in this routine is to update the cookie with the queue handle
    // if 'confirmationCookie' is valid.  If this open-queue request has
    // succeeded, this object should eventually set 'confirmationCookie' to 0
    // (see 'onGetQueueHandleDispatched').  Note that this also applies to the
    // 'mqba::ClientSession' case ('onQueueOpenCb').  The rough equivalent
    // of a client session here is the cluster node session represented by
    // 'requester'.

    if (confirmationCookie) {
        confirmationCookie->d_handle = queueHandle;
    }

    const OpenQueueContext& openQueueContext = *openQueueContext_sp;

    openQueueContext.d_callback(status,
                                queueHandle,
                                openQueueResponse,
                                confirmationCookie);

    QueueLiveState& liveState = openQueueContext.d_queueContext_p->d_liveQInfo;
    --liveState.d_inFlight;
}

void ClusterQueueHelper::finishAllOpening(const QueueContextSp& queueContext,
                                          const bmqp_ctrlmsg::Status& status)
{
    BSLS_ASSERT_SAFE(queueContext);

    bsl::vector<OpenQueueContextSp> contexts(d_allocator_p);
    contexts.swap(queueContext->d_liveQInfo.d_pending);

    for (bsl::vector<OpenQueueContextSp>::const_iterator cIt =
             contexts.begin();
         cIt != contexts.end();
         ++cIt) {
        finishOpening(*cIt,
                      status,
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());
    }

    // Also fail any replica-side 'createQueue' calls parked awaiting local
    // storage/app readiness (see 'QueueLiveState::StoragePendingContext'):
    // this queue is being torn down (unassigned, primary changed, node
    // stopping, ...), so they must not be left to hang until the client's
    // open-queue timeout.
    bsl::vector<QueueLiveState::StoragePendingContext> storagePending(
        d_allocator_p);
    storagePending.swap(queueContext->d_liveQInfo.d_storagePendingContexts);

    for (bsl::vector<QueueLiveState::StoragePendingContext>::const_iterator
             cIt = storagePending.begin();
         cIt != storagePending.end();
         ++cIt) {
        finishOpening(cIt->d_context,
                      status,
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());
    }
}

void ClusterQueueHelper::OpenQueueContext::setQueueContext(
    QueueContext* queueContext)
{
    BSLS_ASSERT_SAFE(!d_queueContext_p);
    BSLS_ASSERT_SAFE(queueContext);

    d_queueContext_p = queueContext;
    // Bump 'd_inFlight' counter
    ++d_queueContext_p->d_liveQInfo.d_inFlight;
}

ClusterQueueHelper::QueueContext*
ClusterQueueHelper::OpenQueueContext::queueContext() const
{
    BSLS_ASSERT_SAFE(d_queueContext_p);

    return d_queueContext_p;
}

// -----------------------------------------
// struct ClusterQueueHelper::QueueLiveState
// -----------------------------------------

// CREATORS
ClusterQueueHelper::QueueLiveState::QueueLiveState(bslma::Allocator* allocator)
: d_id(bmqp::QueueId::k_UNASSIGNED_QUEUE_ID)
, d_subQueueIds(allocator)
, d_nextSubQueueId(bmqimp::QueueManager::k_INITIAL_SUBQUEUE_ID)
, d_queue_sp(0)
, d_numQueueHandles(0)
, d_numHandleCreationsInProgress(0)
, d_queueExpirationTimestampMs(0)
, d_pending(allocator)
, d_storagePendingContexts(allocator)
, d_pendingUpdates(allocator)
, d_inFlight(0)
, d_numReopenQueueRequests(0)
, d_openQueueRetryScheduled(false)
, d_unassignmentRequestLeaseId(0)
{
    // NOTHING
}

// MANIPULATORS
void ClusterQueueHelper::QueueLiveState::resetButKeepPending()
{
    // NOTE: Do not reset d_pending and d_inFlight, and some other data.

    d_id = bmqp::QueueId::k_UNASSIGNED_QUEUE_ID;
    d_queue_sp.reset();
    d_numQueueHandles              = 0;
    d_numHandleCreationsInProgress = 0;
    d_queueExpirationTimestampMs   = 0;
    d_unassignmentRequestLeaseId   = 0;

    d_subQueueIds.clear();
}

// ------------------------
// class ClusterQueueHelper
// ------------------------

unsigned int ClusterQueueHelper::getNextQueueId()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // We use a unique queue id for every queue opened with upstream, and this
    // is used to correlate messages with the queue.  Therefore it is critical
    // we *NEVER* reuse an already existing id; and for performance reason, we
    // don't keep track of the released id ('holes' in the sequence), but
    // simply monotonically increase the number.  Therefore, monitor the
    // evolution of that id, and alarm / panic when it becomes close to limits.
    // The simple and only solution then to remedy will be a bounce of the
    // broker.  If we are rolling over the ids, abort the broker to prevent
    // potential reuse of an active id and mixing queues messages.

    unsigned int res = d_nextQueueId++;

    if (d_nextQueueId == bsl::numeric_limits<unsigned int>::max() / 2) {
        BMQTSK_ALARMLOG_ALARM("CLUSTER_STATE")
            << d_cluster_p->description()
            << " nextQueueId for cluster is at 50% capacity, please schedule a"
            << " bounce of this broker." << BMQTSK_ALARMLOG_END;
    }
    else if (d_nextQueueId ==
             bsl::numeric_limits<unsigned int>::max() / 10 * 9) {
        BMQTSK_ALARMLOG_PANIC("CLUSTER_STATE")
            << d_cluster_p->description()
            << " nextQueueId for cluster is at 90% capacity, please urgently "
            << "schedule a bounce of this broker." << BMQTSK_ALARMLOG_END;
    }
    else if (d_nextQueueId == 0 ||
             d_nextQueueId >= bmqp::QueueId::k_RESERVED_QUEUE_ID) {
        BALL_LOG_ERROR << d_cluster_p->description()
                       << " nextQueueId for cluster " << d_cluster_p->name()
                       << " has reached capacity, aborting the broker to "
                       << "contain the damage !";
        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_QUEUEID_FULL);  // EXIT
    }

    return res;
}

unsigned int
ClusterQueueHelper::getNextSubQueueId(const OpenQueueContextSp& context)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(context);

    QueueLiveState* queueInfo = &context->queueContext()->d_liveQInfo;

    // We use a unique subQueue id for every subStream of the queue opened with
    // upstream, and this is used to correlate messages with the subStream.
    // Therefore it is critical we *NEVER* reuse an already existing
    // subQueueId; and for performance reason, we don't keep track of the
    // released subQueueIds ('holes' in the sequence), but simply monotonically
    // increase the number.  Therefore, monitor the evolution of that
    // subQueueId, and alarm / panic when it becomes close to limits.  The
    // simple and only solution then to remedy will be a bounce of the broker.
    // If we are rolling over the subQueueIds, abort the broker to prevent
    // potential reuse of an active subQueueId and mixing subStreams' messages.

    unsigned int res = queueInfo->d_nextSubQueueId++;

    if (queueInfo->d_nextSubQueueId ==
        bsl::numeric_limits<unsigned int>::max() / 2) {
        BMQTSK_ALARMLOG_ALARM("CLUSTER_STATE")
            << d_cluster_p->description() << " nextSubQueueId for queue "
            << context->queueContext()->uri()
            << " in cluster is at 50% capacity, please schedule a bounce of"
            << " this broker." << BMQTSK_ALARMLOG_END;
    }
    else if (queueInfo->d_nextSubQueueId ==
             bsl::numeric_limits<unsigned int>::max() / 10 * 9) {
        BMQTSK_ALARMLOG_PANIC("CLUSTER_STATE")
            << d_cluster_p->description() << " nextSubQueueId for queue "
            << context->queueContext()->uri()
            << " in cluster is at 90% capacity, please urgently schedule a"
            << " bounce of this broker." << BMQTSK_ALARMLOG_END;
    }
    else if (queueInfo->d_nextSubQueueId == 0 ||
             (queueInfo->d_nextSubQueueId >=
              bmqp::QueueId::k_RESERVED_SUBQUEUE_ID)) {
        BALL_LOG_ERROR << d_cluster_p->description()
                       << " nextSubQueueId for queue "
                       << context->queueContext()->uri() << " in cluster "
                       << d_cluster_p->name()
                       << " has reached capacity, aborting the broker to"
                       << " contain the damage !";
        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_QUEUEID_FULL);  // EXIT
    }

    return res;
}

void ClusterQueueHelper::afterPartitionPrimaryAssignment(
    int                                partitionId,
    mqbnet::ClusterNode*               primary,
    bmqp_ctrlmsg::PrimaryStatus::Value status)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    // This routine is invoked only in the cluster nodes.

    BALL_LOG_INFO << d_cluster_p->description()
                  << " afterPartitionPrimaryAssignment: Partition ["
                  << partitionId << "]: new primary: "
                  << (primary ? primary->nodeDescription() : "** none **")
                  << ", primary status: " << status;

    if (!primary) {
        // We lost the primary of the partition.

        BSLS_ASSERT_SAFE(bmqp_ctrlmsg::PrimaryStatus::E_UNDEFINED == status);

        BALL_LOG_INFO
            << d_cluster_p->description() << " Partition [" << partitionId
            << "] lost its primary, partition has "
            << d_clusterState_p->partitions()[partitionId].numQueuesMapped()
            << " queues mapped.";

        onUpstreamNodeChange(0, partitionId);
        return;  // RETURN
    }
    // There is a valid primary.

    BSLS_ASSERT_SAFE(status != bmqp_ctrlmsg::PrimaryStatus::E_UNDEFINED);

    if (!d_cluster_p->isFSMWorkflow() ||
        status == bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE) {
        restoreState(partitionId);
    }

    if (status == bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE) {
        onUpstreamNodeChange(primary, partitionId);
    }
}

bool ClusterQueueHelper::assignQueue(const QueueContextSp& queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BSLS_ASSERT_SAFE(queueContext);

    // The queue may be assigned: 'openQueue' asks for an assignment while an
    // unassignment request of self's is pending, so the leader orders the new
    // assignment after it.
    bool result = true;

    if (d_cluster_p->isRemote()) {
        // Assigning a queue in a proxy, is simply giving it a new queueId.
        queueContext->d_liveQInfo.d_id = getNextQueueId();
        onQueueContextAssigned(queueContext);
    }
    else if (d_clusterData_p->electorInfo().hasActiveLeader()) {
        if (d_clusterData_p->electorInfo().isSelfLeader()) {
            if (!isSelfAvailable()) {
                // Self is the leader but has not finished recovering its own
                // cluster state yet (not AVAILABLE).  Assigning now would act
                // on a not-yet-replayed cluster state -- e.g. mint a fresh
                // queue key that conflicts with the recovered assignment once
                // the CSL backlog is applied.  Leave the queue unassigned; it
                // is re-driven by 'restoreState' on transition to AVAILABLE.

                BMQ_LOGTHROTTLE_INFO
                    << d_cluster_p->description()
                    << " Cannot proceed with queueAssignment of '"
                    << queueContext->uri()
                    << "' (self is leader but not yet AVAILABLE).";
            }
            else {
                bmqp_ctrlmsg::Status status(d_allocator_p);

                // Dedup (already pending/assigned) is decided in
                // 'startQueueAssignment', which both this self path and a
                // peer's queueAssignmentRequest reach.
                d_clusterStateManager_p->assignQueue(queueContext->uri(),
                                                     &status);

                if (isAssignmentRejected(status)) {
                    result = false;
                    finishAllOpening(queueContext, status);
                }
            }
        }
        else {
            requestQueueAssignment(queueContext->uri());
        }
    }
    else {
        // Queue not yet assigned, because we don't have a leader (or leader is
        // not active) at the moment, nothing to be done; the queue will
        // automatically be re-processed once we have an active leader.

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << " Cannot proceed with queueAssignment of '"
                             << queueContext->uri()
                             << "' (waiting for an ACTIVE leader).";
    }

    return result;
}

void ClusterQueueHelper::requestQueueAssignment(const bmqt::Uri& uri)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterData_p->electorInfo().hasActiveLeader());
    BSLS_ASSERT_SAFE(!d_clusterData_p->electorInfo().isSelfLeader());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(uri.isCanonical());

    bmqp_ctrlmsg::NodeStatus::Value status =
        d_clusterData_p->membership().selfNodeStatus();

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE != status) {
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << " Cannot proceed with queueAssignment of '"
                             << uri << "' because self is " << status;
        return;  // RETURN
    }

    mqbc::ClusterNodeSession* leader =
        d_clusterData_p->membership().getClusterNodeSession(
            d_clusterData_p->electorInfo().leaderNode());

    status = leader->nodeStatus();
    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE != status) {
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << " Cannot proceed with queueAssignment of '"
                             << uri << "' because the leader is " << status;
        return;  // RETURN
    }

    RequestSp request = d_cluster_p->requestManager().createRequest();
    bmqp_ctrlmsg::QueueAssignmentRequest& queueAssignmentRequest =
        request->request()
            .choice()
            .makeClusterMessage()
            .choice()
            .makeQueueAssignmentRequest();
    queueAssignmentRequest.queueUri() = uri.asString();

    request->setResponseCb(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onQueueAssignmentResponse,
                              this,
                              bdlf::PlaceHolders::_1,  // requestContext
                              uri,
                              d_clusterData_p->electorInfo().leaderNode()));

    bsls::TimeInterval timeoutMs;
    timeoutMs.setTotalMilliseconds(d_clusterData_p->clusterConfig()
                                       .queueOperations()
                                       .assignmentTimeoutMs());
    bmqt::GenericResult::Enum rc = d_cluster_p->sendRequest(
        request,
        0,  // target (i.e., leader)
        timeoutMs);

    if (rc == bmqt::GenericResult::e_NOT_CONNECTED) {
        // Lost connection with the leader... this will be auto-retried when a
        // new leader becomes elected.
        return;  // RETURN
    }

    if (rc != bmqt::GenericResult::e_SUCCESS) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << " Error while sending request to leader [rc: " << rc
            << ", request: " << request->request() << "]";
    }
}

void ClusterQueueHelper::requestQueueUnassignment(
    const QueueContextSp& queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    const bmqt::Uri& uri         = queueContext->uri();
    const int        partitionId = queueContext->partitionId();

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterData_p->electorInfo().hasActiveLeader());
    BSLS_ASSERT_SAFE(!d_clusterData_p->electorInfo().isSelfLeader());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(uri.isCanonical());

    mqbc::ClusterNodeSession* leader =
        d_clusterData_p->membership().getClusterNodeSession(
            d_clusterData_p->electorInfo().leaderNode());

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE != leader->nodeStatus()) {
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << " Cannot proceed with queueUnassignment of '"
                             << uri << "' because the leader is "
                             << leader->nodeStatus();
        return;  // RETURN
    }

    RequestSp request = d_cluster_p->requestManager().createRequest();
    bmqp_ctrlmsg::QueueUnassignmentRequest& queueUnassignmentRequest =
        request->request()
            .choice()
            .makeClusterMessage()
            .choice()
            .makeQueueUnassignmentRequest();
    queueUnassignmentRequest.queueUri()    = uri.asString();
    queueUnassignmentRequest.partitionId() = partitionId;
    queueContext->key().loadBinary(&queueUnassignmentRequest.queueKey());

    // The leader refuses the request if self is no longer the primary under
    // this leaseId.
    const unsigned int leaseId =
        d_clusterState_p->partition(partitionId).primaryLeaseId();
    queueUnassignmentRequest.primaryLeaseId() = leaseId;

    request->setResponseCb(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onQueueUnassignmentResponse,
                              this,
                              bdlf::PlaceHolders::_1,  // requestContext
                              queueContext,
                              d_clusterData_p->electorInfo().leaderNode()));

    bsls::TimeInterval timeoutMs;
    timeoutMs.setTotalMilliseconds(d_clusterData_p->clusterConfig()
                                       .queueOperations()
                                       .assignmentTimeoutMs());
    bmqt::GenericResult::Enum rc = d_cluster_p->sendRequest(
        request,
        0,  // target (i.e., leader)
        timeoutMs);

    if (rc == bmqt::GenericResult::e_NOT_CONNECTED) {
        // Lost connection with the leader; the queue will be re-considered for
        // GC later.
        return;  // RETURN
    }

    if (rc != bmqt::GenericResult::e_SUCCESS) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << " Error while sending queueUnassignment request to leader "
            << "[rc: " << rc << ", request: " << request->request() << "]";
        return;  // RETURN
    }

    queueContext->d_liveQInfo.d_unassignmentRequestLeaseId = leaseId;
}

void ClusterQueueHelper::onQueueUnassignmentResponse(
    const RequestSp&      requestContext,
    const QueueContextSp& queueContext,
    mqbnet::ClusterNode*  responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Best-effort: the queue is actually removed only when the leader's
    // QueueUnAssignmentAdvisory commits ('onQueueUnassigned').  A failure here
    // just means this GC attempt did not take; the queue will be re-considered
    // on a subsequent GC.  Log failures for diagnostics.
    const bmqp_ctrlmsg::ControlMessage& response = requestContext->response();
    if (!response.choice().isStatusValue()) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description() << " queueUnassignment request for ["
            << queueContext->uri() << "] to "
            << (responder ? responder->nodeDescription() : "** none **")
            << " received a non-status response: " << response;
        return;  // RETURN
    }

    const bmqp_ctrlmsg::Status& status = response.choice().status();
    if (status.category() == bmqp_ctrlmsg::StatusCategory::E_SUCCESS) {
        return;  // RETURN
    }

    BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                         << " queueUnassignment request for ["
                         << queueContext->uri() << "] to "
                         << (responder ? responder->nodeDescription()
                                       : "** none **")
                         << " did not succeed: " << response;

    if (status.category() != bmqp_ctrlmsg::StatusCategory::E_REFUSED ||
        (status.code() != mqbi::ClusterErrorCode::e_SOURCE_NOT_PRIMARY &&
         status.code() != mqbi::ClusterErrorCode::e_UNKNOWN_QUEUE)) {
        // An unassignment requested earlier may still commit: the request
        // timed out, or the leader is not active ('e_NOT_LEADER') or failed
        // to propose ('e_CSL_FAILURE').
        return;  // RETURN
    }

    // An active leader refused the request as stale.  Any unassignment
    // requested earlier has committed or will never commit.  Clear the marker
    // of this request and process the open requests parked behind the marker.
    // This is to avoid parking them until a later GC request commits.
    const unsigned int requestLeaseId = requestContext->request()
                                            .choice()
                                            .clusterMessage()
                                            .choice()
                                            .queueUnassignmentRequest()
                                            .primaryLeaseId();
    QueueLiveState& liveQInfo = queueContext->d_liveQInfo;
    if (liveQInfo.d_unassignmentRequestLeaseId == requestLeaseId) {
        liveQInfo.d_unassignmentRequestLeaseId = 0;

        if (isQueueAssigned(*queueContext)) {
            onQueueContextAssigned(queueContext);
        }
    }
}

void ClusterQueueHelper::processQueueUnassignmentRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbnet::ClusterNode*                requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(requester);
    BSLS_ASSERT_SAFE(request.choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(request.choice()
                         .clusterMessage()
                         .choice()
                         .isQueueUnassignmentRequestValue());

    bmqp_ctrlmsg::ControlMessage response(d_allocator_p);
    response.rId()               = request.rId();
    bmqp_ctrlmsg::Status& status = response.choice().makeStatus();
    status.category()            = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
    status.code()                = 0;

    // Only the active leader may broadcast a QueueUnAssignmentAdvisory.
    if (!d_clusterData_p->electorInfo().isSelfActiveLeader()) {
        status.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()     = mqbi::ClusterErrorCode::e_NOT_LEADER;
        status.message()  = "Not an active leader";
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }

    const bmqp_ctrlmsg::QueueUnassignmentRequest& req =
        request.choice().clusterMessage().choice().queueUnassignmentRequest();
    bmqt::Uri uri(req.queueUri(), d_allocator_p);

    // Only an assigned queue can be unassigned.  Otherwise (already gc'd, or a
    // stale/duplicate request) there is nothing to do, reported as success.
    // Hold the context by value: a single-node cluster commits the
    // unassignment inline below, which may erase it from 'd_queues'.
    QueueContextMapIter qcIt = d_queues.find(uri);
    if (qcIt == d_queues.end() || !qcIt->second->d_stateQInfo_sp) {
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }
    QueueContextSp                     queueContextSp = qcIt->second;
    const mqbc::ClusterStateQueueInfo* qinfo =
        queueContextSp->d_stateQInfo_sp.get();

    // Refuse if the request's queueKey is not the queue assigned here now: the
    // queue was unassigned and reassigned under the same uri after the request
    // was sent.
    const mqbu::StorageKey requestedKey(
        mqbu::StorageKey::BinaryRepresentation(),
        req.queueKey().data());
    if (requestedKey != qinfo->key()) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description() << ": refusing to unassign queue ["
            << uri << "] requested by " << requester->nodeDescription()
            << " under queueKey " << requestedKey << "; the queue here has "
            << "queueKey " << qinfo->key();
        status.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()     = mqbi::ClusterErrorCode::e_UNKNOWN_QUEUE;
        status.message()  = "Stale queueKey";
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }

    // The requester asks because the queue is idle on it.  Once the partition
    // moves to another primary, that observation says nothing about the queue
    // the new primary now serves, so refuse a request made under an older
    // leaseId.  A requester that sends no leaseId sends 0.
    const unsigned int leaseId =
        d_clusterState_p->partition(qinfo->partitionId()).primaryLeaseId();
    if (req.primaryLeaseId() != 0 && req.primaryLeaseId() != leaseId) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description() << ": refusing to unassign queue ["
            << uri << "] requested by " << requester->nodeDescription()
            << " under leaseId " << req.primaryLeaseId() << "; partition "
            << qinfo->partitionId() << " is at leaseId " << leaseId;
        status.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()     = mqbi::ClusterErrorCode::e_SOURCE_NOT_PRIMARY;
        status.message()  = "Stale primary leaseId";
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }

    if (d_cluster_p->isRaftEnabled() &&
        d_clusterState_p->availability().appliedLeaseId(
            qinfo->partitionId()) != leaseId) {
        // The leaseId this node applied from the CSL differs from the term
        // this node's partition Raft reported.  This is to avoid accepting a
        // request made under a leaseId that a 'PartitionPrimaryAdvisory'
        // already superseded in the CSL.
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description() << ": refusing to unassign queue ["
            << uri << "] requested by " << requester->nodeDescription()
            << "; partition " << qinfo->partitionId() << " is at leaseId "
            << leaseId << ", leaseId applied from the CSL "
            << d_clusterState_p->availability().appliedLeaseId(
                   qinfo->partitionId());
        status.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()     = mqbi::ClusterErrorCode::e_SOURCE_NOT_PRIMARY;
        status.message()  = "Stale primary leaseId";
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }

    if (qinfo->isUnassigning(electorTerm())) {
        // An unassignment is already in flight this term; it may still commit.
        // (A marker from an earlier term did not commit, so fall through and
        // publish again.)
        d_clusterData_p->messageTransmitter().sendMessage(response, requester);
        return;  // RETURN
    }

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": leader unassigning queue [" << uri
                         << "] on request from "
                         << requester->nodeDescription();

    bdlma::LocalSequentialAllocator<1024>    localAlloc(d_allocator_p);
    bmqp_ctrlmsg::ControlMessage             controlMsg(&localAlloc);
    bmqp_ctrlmsg::QueueUnAssignmentAdvisory& queueAdvisory =
        controlMsg.choice()
            .makeClusterMessage()
            .choice()
            .makeQueueUnAssignmentAdvisory();

    mqbc::ClusterUtil::populateQueueUnAssignmentAdvisory(&queueAdvisory,
                                                         d_clusterData_p,
                                                         uri,
                                                         qinfo->key(),
                                                         qinfo->partitionId(),
                                                         *d_clusterState_p);

    if (0 == d_clusterStateManager_p->unassignQueue(queueAdvisory)) {
        mqbc::ClusterUtil::setPendingUnassignment(d_clusterState_p,
                                                  *d_clusterData_p,
                                                  uri);
    }
    else {
        status.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()     = mqbi::ClusterErrorCode::e_CSL_FAILURE;
        status.message()  = "Failed to propose queue unassignment";
    }

    d_clusterData_p->messageTransmitter().sendMessage(response, requester);
}

void ClusterQueueHelper::onQueueAssignmentResponse(
    const RequestSp&     requestContext,
    const bmqt::Uri&     uri,
    mqbnet::ClusterNode* responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(uri.isCanonical());

    if (responder != d_clusterData_p->electorInfo().leaderNode()) {
        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << " Received queueAssignmentResponse: "
                             << requestContext->response()
                             << ", from: " << responder->nodeDescription()
                             << ", but current leader/active-node is: "
                             << (d_clusterData_p->electorInfo().leaderNode()
                                     ? d_clusterData_p->electorInfo()
                                           .leaderNode()
                                           ->nodeDescription()
                                     : "** none **")
                             << ". Ignoring this response.";
        return;  // RETURN

        // Note that we don't remove QueueContext from the 'pendingContext'
        // list when we send a queueAssignmentRequest, which means if/when
        // there is a new leader/active-node, a queueAssignmentRequest for that
        // QueueContext will be sent to that node.  So there is no need to send
        // this failed queueAssignmentRequest to new leader/active-node at this
        // point.
    }

    // Response must be a status (either 'success' or 'failure').

    if (!requestContext->response().choice().isStatusValue()) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << " Received unexpected queueAssignmentResponse from '"
            << responder->nodeDescription()
            << "': " << requestContext->response();
        BSLS_ASSERT_SAFE(false && "Unexpected queueAssignment response type");
        return;  // RETURN
    }

    const bmqp_ctrlmsg::Status& status =
        requestContext->response().choice().status();

    if (status.category() == bmqp_ctrlmsg::StatusCategory::E_SUCCESS) {
        // Simply log it; this message is purely informal, and prior to that,
        // the 'leader' would have emitted a 'queueAssignmentAdvisory' message.
        // We however can't assert that the corresponding 'queueContext' now
        // exists and the queue is assigned, because the
        // 'queueAssignmentAdvisory' message may have been dropped due to
        // change of leader.

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << " Received queueAssignment response from '"
                             << responder->nodeDescription()
                             << "': " << requestContext->response();
    }
    else {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << " Received queueAssignment ERROR response from '"
            << responder->nodeDescription()
            << "': " << requestContext->response();
        if (requestContext->result() == bmqt::GenericResult::e_TIMEOUT) {
            // The request timed out, that's not good; can't do more than
            // retrying.  Note that we are here implies that self node still
            // perceives 'responser' as the leader/active-node.  So its okay to
            // just resent the request.

            requestQueueAssignment(uri);
        }
        else if (requestContext->result() == bmqt::GenericResult::e_CANCELED) {
            // The request was canceled, this means the leader's connection was
            // lost; nothing to do, a new leader will be elected and the
            // assignment process will be automatically re-initiated at this
            // time.
        }
        else if (requestContext->result() == bmqt::GenericResult::e_REFUSED) {
            if (status.code() == mqbi::ClusterErrorCode::e_NOT_LEADER) {
                // The leader changed by the time our request reached it; we
                // don't have to do anything here: since the leader changed, we
                // must have (or will shortly) received a notification about
                // the new leader, and in the 'onClusterLeader' one thing we do
                // is re-emit an assignmentRequest for any unassigned queue,
                // this current one being part of them.
            }
            else if (isAssignmentRejected(status)) {
                // Second openQueue for unassigned queue can result in second
                // QueueAssignmentRequest, so this can be the second response
                // after queue is already erased (upon the first response).
                // Note that the first QueueAssignmentResponse does responds to
                // the second openQueue request (see d_liveQInfo.d_pending).

                QueueContextMapIter qit = d_queues.find(uri);
                if (qit != d_queues.end()) {
                    finishAllOpening(qit->second, status);
                    d_queues.erase(qit);
                }
            }
        }
        else {
            BSLS_ASSERT_SAFE(false && "Unexpected queueAssignment response");
        }
    }
}

void ClusterQueueHelper::onQueueContextAssigned(
    const QueueContextSp& queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(isQueueAssigned(*(queueContext.get())));

    const int  pid         = queueContext->partitionId();
    const bool havePending = !queueContext->d_liveQInfo.d_pending.empty();
    bool       haveActivePrimary = true;
    bool       isAvailable       = true;

    if (d_cluster_p->isRemote()) {
        BSLS_ASSERT_SAFE(mqbi::Storage::k_INVALID_PARTITION_ID == pid);

        haveActivePrimary = d_clusterData_p->electorInfo().hasActiveLeader();
    }
    else {
        // Cluster member.

        BSLS_ASSERT_SAFE(mqbi::Storage::k_INVALID_PARTITION_ID != pid);
        const ClusterStatePartitionInfo& pinfo = d_clusterState_p->partition(
            pid);

        if (!isSelfAvailable()) {
            // Self is not available, we have to postpone processing the queue
            // opening.

            isAvailable = false;
        }
        else if (!pinfo.primaryNode() ||
                 bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE !=
                     pinfo.primaryStatus()) {
            // We don't have a primary or primary is passive, we have to
            // postpone processing the queue opening.

            haveActivePrimary = false;
        }
        // Replicas create/update/delete storage upon Replication events
        // (queueCreationCb/queueDeletionCb)
    }

    BALL_LOGTHROTTLE_INFO_BLOCK(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)
    {
        BALL_LOG_OUTPUT_STREAM << "[THROTTLED] " << d_cluster_p->description()
                               << ": ";

        if (d_cluster_p->isRemote()) {
            BALL_LOG_OUTPUT_STREAM << "Queue '" << queueContext->uri()
                                   << "' now assigned.";
            if (!havePending) {
                // If no pending contexts, nothing more to do here but log.
                BALL_LOG_OUTPUT_STREAM
                    << " No pending contexts for the queue.";
            }
            else if (!haveActivePrimary) {
                // No active leader in proxy (implies no active node).

                BALL_LOG_OUTPUT_STREAM
                    << " Queue has "
                    << queueContext->d_liveQInfo.d_pending.size()
                    << " pending contexts but there is no ACTIVE leader.";
            }
            else {
                BALL_LOG_OUTPUT_STREAM
                    << " Proceeding with "
                    << queueContext->d_liveQInfo.d_pending.size()
                    << " associated pending contexts.";
            }
        }
        else {
            const mqbnet::ClusterNode* primaryNode =
                d_clusterState_p->partition(pid).primaryNode();

            BALL_LOG_OUTPUT_STREAM << "Queue '" << queueContext->uri()
                                   << "' now assigned to Partition [" << pid
                                   << "]";
            if (primaryNode) {
                BALL_LOG_OUTPUT_STREAM
                    << " (" << primaryNode->nodeDescription() << ").";
            }
            else {
                BALL_LOG_OUTPUT_STREAM << " (*no primary*).";
            }

            if (!havePending) {
                // If no pending contexts, nothing more to do here but log.
                BALL_LOG_OUTPUT_STREAM
                    << " No pending contexts for the queue.";
            }
            else if (!isAvailable) {
                // Self is not available, we have to postpone processing the
                // queue opening.

                BALL_LOG_OUTPUT_STREAM
                    << " There are "
                    << queueContext->d_liveQInfo.d_pending.size()
                    << " associated pending contexts, but self is not "
                    << "AVAILABLE. Current self node status: "
                    << d_clusterData_p->membership().selfNodeStatus();
            }
            else if (!haveActivePrimary) {
                // We don't have a primary or primary is passive, we have to
                // postpone processing the queue opening.

                BALL_LOG_OUTPUT_STREAM
                    << " There are "
                    << queueContext->d_liveQInfo.d_pending.size()
                    << " associated pending contexts, waiting for an ACTIVE "
                    << "primary for the partition. Current primary: "
                    << (primaryNode ? primaryNode->nodeDescription()
                                    : "** null **");
            }
            else {
                BALL_LOG_OUTPUT_STREAM
                    << " Proceeding with "
                    << queueContext->d_liveQInfo.d_pending.size()
                    << " associated pending contexts.";
            }
        }
    }

    // REVISIT: 'processOpenQueueRequest' seems to do similar (possibly
    // redundant) check for 'hasActiveAvailablePrimary',
    if (havePending && haveActivePrimary && isAvailable) {
        processPendingContexts(queueContext.get());
    }
}

void ClusterQueueHelper::finishReopening(
    QueueContext*                                queueContext,
    StreamsMap::iterator                         sqit,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    SubQueueContext&      subQueueContext    = sqit->value();
    SubQueueContext::Enum state              = subQueueContext.d_state;
    bool                  isValid            = true;
    const unsigned int    upstreamSubQueueId = sqit->subId();

    bsl::vector<SubQueueContext::PendingClose> pendingClose(d_allocator_p);
    pendingClose.swap(subQueueContext.d_pendingCloseRequests);
    for (size_t i = 0; i < pendingClose.size(); ++i) {
        if (state == SubQueueContext::k_OPEN && isValid) {
            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description()
                << ": sending pending Close request with parameters ["
                << pendingClose[i].d_handleParameters << "].";

            sendCloseQueueRequest(pendingClose[i].d_handleParameters,
                                  sqit,
                                  queueContext->partitionId(),
                                  pendingClose[i].d_callback);
        }
        else {
            // 'sqit' is invalidated or the state is not OPEN.
            BMQ_LOGTHROTTLE_WARN
                << d_cluster_p->description()
                << ": not sending excessive pending Close request"
                << " with parameters [" << pendingClose[i].d_handleParameters
                << "].";

            if (pendingClose[i].d_callback) {
                bmqp_ctrlmsg::Status status;

                status.category() =
                    bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT;
                status.code() = -1;
                status.message() =
                    "Attempting to release queue handle for invalid stream.";

                pendingClose[i].d_callback(status);
            }
        }
        if (isValid) {
            isValid = subtractCounters(&queueContext->d_liveQInfo,
                                       pendingClose[i].d_handleParameters,
                                       sqit);
            // 'false' means 'sqit' is deleted (all counters are zeroes)
        }
    }
    const bsls::Types::Uint64 generationCount = cycle->generationCount();

    if (isValid && state == SubQueueContext::k_OPEN) {
        // Remains valid if subQueueContext was not erased
        // after processing all pending close requests.

        QueueLiveState& qinfo = queueContext->d_liveQInfo;

        mqbi::Queue*     queueptr = qinfo.d_queue_sp.get();
        const bmqt::Uri& uri      = queueContext->uri();

        BSLS_ASSERT_SAFE(queueptr);
        BSLS_ASSERT_SAFE(isQueueAssigned(*queueContext));

        // We have upstream node.  Send the configure-queue request.

        // Make a copy of the stream parameters, and replace the upstreamSubId
        // if needed.
        bmqp_ctrlmsg::StreamParameters streamParamsCopy;

        // TODO: remove this not thread-safe use of 'getUpstreamParameters'.
        if (!queueptr->getUpstreamParameters(&streamParamsCopy,
                                             upstreamSubQueueId)) {
            ball::Severity::Level logSeverity = ball::Severity::e_WARN;

            if (bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID == upstreamSubQueueId) {
                // There is an optimization in
                // RelayQueueEngine::configureHandle not to send producer
                // parameters upstream if they are the same as default
                // constructed.  In this case the UpstreamParameters cache does
                // not have parameters for the k_DEFAULT_SUBQUEUE_ID.
                logSeverity = ball::Severity::e_INFO;

                // Consider this queue successfully reopen
                notifyQueue(queueContext,
                            bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID,
                            generationCount,
                            true);
            }
            BALL_LOGTHROTTLE_INFO_BLOCK(k_MAX_INSTANT_MESSAGES,
                                        k_NS_PER_MESSAGE)
            {
                BALL_LOG_STREAM(logSeverity)
                    << d_cluster_p->description()
                    << ": not sending a configure-queue request in response to"
                    << " ReopenQueue response, for queue [" << uri
                    << "], as the queue is not configured for upstream "
                       "subQueue "
                    << bmqp::QueueId::SubQueueIdInt(upstreamSubQueueId);
            }
        }
        else if (!sendConfigureQueueRequest(
                     streamParamsCopy,
                     queueptr->id(),
                     queueptr->uri(),
                     bdlf::BindUtil::bindS(
                         d_allocator_p,
                         &ClusterQueueHelper::reconfigureCallback,
                         this,
                         bdlf::PlaceHolders::_1,
                         bdlf::PlaceHolders::_2,
                         cycle),
                     true,  // is a reconfigure-queue request
                     activeNode,
                     generationCount,
                     sqit->subId())) {
            // Assume sending has failed due to a disconnect, therefore, there
            // is no need to roll back the result of ReOpen request. Decrement
            // all counters. Do not report "state is restored"
            state = SubQueueContext::k_CLOSED;
            setStreamState(&subQueueContext, SubQueueContext::k_CLOSED);

            // TBD: Note that invoking 'd_queue_p->streamParameters()' above is
            // not thread safe as queue's parameteres are supposed to be
            // read/written only from the queue-dispatcher thread.  This will
            // be fixed eventually.

            // Abort restore of the state: the channel is no longer valid,
            // we'll wait for a new one to be active and will restart restoring
            // the state from the beginning.
        }
    }
    if (state == SubQueueContext::k_FAILED) {
        notifyQueue(queueContext,
                    upstreamSubQueueId,
                    generationCount,
                    false,
                    false);  // isWriterOnly
    }

    if (0 == --queueContext->d_liveQInfo.d_numReopenQueueRequests) {
        processPendingContexts(queueContext);
    }
}

void ClusterQueueHelper::processPendingContexts(QueueContext* queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (queueContext->d_liveQInfo.d_pending.empty()) {
        return;  // RETURN
    }

    // Swap the contexts to process them one by one and also clear the
    // pendingContexts of the queue info: they will be enqueued back, if
    // needed.
    bsl::vector<OpenQueueContextSp> contexts(d_allocator_p);
    contexts.swap(queueContext->d_liveQInfo.d_pending);

    BALL_LOG_INFO << d_cluster_p->description() << ": Proceeding with "
                  << contexts.size() << " associated pending contexts for '"
                  << queueContext->uri() << "'";

    for (bsl::vector<OpenQueueContextSp>::iterator it = contexts.begin();
         it != contexts.end();
         ++it) {
        processOpenQueueRequest(*it);
    }
}

void ClusterQueueHelper::scheduleOpenQueueRetry(
    QueueContext*             queueContext,
    const OpenQueueContextSp& context)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    QueueLiveState& qinfo = queueContext->d_liveQInfo;

    qinfo.d_pending.push_back(context);

    if (qinfo.d_openQueueRetryScheduled || d_cluster_p->isStopping()) {
        return;  // RETURN
    }

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description() << ": retrying open "
                         << "queue request for " << queueContext->uri()
                         << " in " << k_OPEN_QUEUE_RETRY_MS << " ms.";

    bsls::TimeInterval after(bmqu::Time::nowMonotonicClock());
    after.addMilliseconds(k_OPEN_QUEUE_RETRY_MS);

    qinfo.d_openQueueRetryScheduled = true;
    d_clusterData_p->scheduler().scheduleEvent(
        &qinfo.d_openQueueRetryHandle,
        after,
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onOpenQueueRetry,
                              this,
                              queueContext->uri()));
}

void ClusterQueueHelper::onOpenQueueRetry(const bmqt::Uri& uri)
{
    // executed by the *SCHEDULER* thread

    if (d_cluster_p->isStopping()) {
        return;  // RETURN
    }

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onOpenQueueRetryDispatched,
                              this,
                              uri),
        d_cluster_p);
}

void ClusterQueueHelper::onOpenQueueRetryDispatched(const bmqt::Uri& uri)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // The queue context may have been removed since the event was scheduled,
    // taking the pending contexts with it.
    QueueContextMapIter it = d_queues.find(uri);
    if (it == d_queues.end()) {
        return;  // RETURN
    }

    it->second->d_liveQInfo.d_openQueueRetryScheduled = false;

    if (d_cluster_p->isStopping()) {
        return;  // RETURN
    }

    processPendingContexts(it->second.get());
}

void ClusterQueueHelper::onStorageReady(int partitionId, const bmqt::Uri& uri)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    QueueContextMapIter qit = d_queues.find(uri);
    if (qit == d_queues.end()) {
        return;  // RETURN
    }

    const QueueContextSp queueContext = qit->second;
    if (queueContext->d_liveQInfo.d_storagePendingContexts.empty()) {
        return;  // RETURN
    }

    if (!hasActiveAvailablePrimary(partitionId)) {
        // Keep the entries parked; 'restoreStateCluster' resumes them once the
        // partition has an ACTIVE primary.
        return;  // RETURN
    }

    BALL_LOG_INFO << d_cluster_p->description() << ": storage/app ready for '"
                  << uri << "' (partitionId: " << partitionId << "); resuming "
                  << queueContext->d_liveQInfo.d_storagePendingContexts.size()
                  << " parked createQueue call(s)";

    restartStaleStoragePending(queueContext.get());
    replayStoragePending(queueContext.get());
    onQueueContextAssigned(queueContext);
}

void ClusterQueueHelper::restartStaleStoragePending(QueueContext* queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    QueueLiveState&           qinfo    = queueContext->d_liveQInfo;
    const bsls::Types::Uint64 genCount = currentGenCount(
        queueContext->partitionId());

    bsl::vector<QueueLiveState::StoragePendingContext>::iterator it =
        qinfo.d_storagePendingContexts.begin();
    while (it != qinfo.d_storagePendingContexts.end()) {
        if (it->d_generationCount == genCount) {
            ++it;
            continue;  // CONTINUE
        }

        if (it->d_upstreamNode) {
            // Same rollback as a failed open in 'onOpenQueueResponse'.
            StreamsMap::iterator subStreamIt =
                qinfo.d_subQueueIds.findBySubIdSafe(
                    it->d_context->d_upstreamSubQueueId);
            if (subStreamIt != qinfo.d_subQueueIds.end()) {
                bmqp::QueueUtil::subtractHandleParameters(
                    &subStreamIt->value().d_parameters,
                    it->d_context->d_handleParameters);
            }
        }

        BALL_LOG_INFO << d_cluster_p->description()
                      << ": restarting createQueue for '"
                      << queueContext->uri() << "' parked under generation "
                      << it->d_generationCount << ", current generation "
                      << genCount;

        qinfo.d_pending.push_back(it->d_context);
        it = qinfo.d_storagePendingContexts.erase(it);
    }
}

void ClusterQueueHelper::replayStoragePending(QueueContext* queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Swap out to re-attempt one by one; a re-attempt that is still not
    // ready will re-park itself into (the now-empty)
    // 'd_storagePendingContexts' via 'createQueue'.
    bsl::vector<QueueLiveState::StoragePendingContext> pending(d_allocator_p);
    pending.swap(queueContext->d_liveQInfo.d_storagePendingContexts);

    for (bsl::vector<QueueLiveState::StoragePendingContext>::const_iterator
             it = pending.cbegin();
         it != pending.cend();
         ++it) {
        createQueue(it->d_context,
                    it->d_openQueueResponse,
                    it->d_upstreamNode);
    }
}

void ClusterQueueHelper::assignUpstreamSubqueueId(
    const OpenQueueContextSp& context)
{
    BSLS_ASSERT_SAFE(context);

    QueueLiveState&   info = context->queueContext()->d_liveQInfo;
    const bsl::string appId(
        bmqp::QueueUtil::extractAppId(context->d_handleParameters),
        d_allocator_p);
    StreamsMap::const_iterator it = info.d_subQueueIds.findByAppIdSafe(appId);

    if (it != info.d_subQueueIds.end()) {
        context->d_upstreamSubQueueId = it->subId();
        return;  // RETURN
    }

    bdlb::NullableValue<bmqp_ctrlmsg::SubQueueIdInfo> subQueueIdInfo =
        context->d_handleParameters.subIdInfo();

    if (appId == bmqp::ProtocolUtil::k_DEFAULT_APP_ID) {

        context->d_upstreamSubQueueId = bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID;
    }
    else {
        BSLS_ASSERT_SAFE(!subQueueIdInfo.isNull());

        // Keep an id assigned before the stream was erased.
        if (context->d_upstreamSubQueueId ==
            bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID) {
            context->d_upstreamSubQueueId = getNextSubQueueId(context);
        }
        BSLS_ASSERT_SAFE(context->d_upstreamSubQueueId !=
                         bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID);

        // Store the upstream subQueueId in place of the downstream subId of
        // the request.  This is to avoid the Reopen request
        // ('sendReopenQueueRequest') advertising the downstream subId.
        subQueueIdInfo.value().subId() = context->d_upstreamSubQueueId;
    }

    info.d_subQueueIds.insert(appId,
                              context->d_upstreamSubQueueId,
                              SubQueueContext(context->queueContext()->uri(),
                                              subQueueIdInfo,
                                              d_allocator_p));
}

void ClusterQueueHelper::processOpenQueueRequest(
    const OpenQueueContextSp& context)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(context);
    BSLS_ASSERT_SAFE(isQueueAssigned(*(context->queueContext())));

    // At this time, the Queue must have been assigned an id/partition.

    if (d_cluster_p->isRemote()) {
        if (!d_clusterData_p->electorInfo().hasActiveLeader()) {
            context->queueContext()->d_liveQInfo.d_pending.push_back(context);
            return;  // RETURN
        }

        assignUpstreamSubqueueId(context);

        sendOpenQueueRequest(context);
        return;  // RETURN
    }

    const int pid = context->queueContext()->partitionId();

    if (hasPendingUnassignmentRequest(*context->queueContext())) {
        // Self asked the leader to unassign this idle queue.  Serving the open
        // request now would write under a queueKey the advisory is about to
        // remove, so park it.  'openQueue' asks for a reassignment that brings
        // the queue back and drains the parked requests.
        context->queueContext()->d_liveQInfo.d_pending.push_back(context);
        return;  // RETURN
    }
    if (d_cluster_p->isRaftEnabled() &&
        !d_clusterData_p->electorInfo().hasActiveLeader()) {
        // Park until this node applies the CSL leader's 'LeaderAdvisory'.
        // This is to avoid serving the queue while an unassignment proposed
        // in an earlier CSL term can still commit with that advisory.
        // 'onClusterLeader' processes the parked requests ('restoreState').
        context->queueContext()->d_liveQInfo.d_pending.push_back(context);
        return;  // RETURN
    }
    if (hasActiveAvailablePrimary(pid) && isSelfAvailable()) {
        if (d_clusterState_p->isSelfPrimary(pid)) {
            // At primary.

            // Allocate the upstream subQueueId here too, though self has no
            // upstream.  'RootQueueEngine::getHandle' gives the App this id.
            // The id outlives the role: 'convertToLocal' keeps the ids a
            // replica allocated, and the Reopen request carries the id after
            // primaryship moves away.
            assignUpstreamSubqueueId(context);

            // As for a replica: the id is this node's own and outlives the
            // role, so a queue that has been local since it was created has
            // one ready the moment primaryship moves away.
            if (context->queueContext()->d_liveQInfo.d_id ==
                bmqp::QueueId::k_UNASSIGNED_QUEUE_ID) {
                context->queueContext()->d_liveQInfo.d_id = getNextQueueId();
            }

            // Load the routing configuration and inject the downstream
            // handle parameters into the "response"
            BSLS_ASSERT_SAFE(context->d_domain_p);

            bmqp_ctrlmsg::OpenQueueResponse openQueueResp;

            context->d_domain_p->loadRoutingConfiguration(
                &openQueueResp.routingConfiguration());

            openQueueResp.deduplicationTimeMs() =
                context->d_domain_p->config()->deduplicationTimeMs();
            openQueueResp.originalRequest().handleParameters() =
                context->d_handleParameters;
            openQueueResp.originalRequest().handleParameters().qId() =
                context->queueContext()->d_liveQInfo.d_id;

            bool rc = createQueue(context,
                                  openQueueResp,
                                  0);  // upstream == self == null

            if (rc) {
                mqbc::ClusterState::DomainState& domState =
                    d_clusterState_p->getDomainState(
                        context->d_domain_p->name());
                domState.adjustOpenedQueueCount(1);
            }
        }
        else {
            // We are a replica for the queue.
            // Make sure it has a unique upstream id associated, if we
            // haven't already done so, assign one now.
            if (context->queueContext()->d_liveQInfo.d_id ==
                bmqp::QueueId::k_UNASSIGNED_QUEUE_ID) {
                context->queueContext()->d_liveQInfo.d_id = getNextQueueId();
            }

            assignUpstreamSubqueueId(context);

            sendOpenQueueRequest(context);
        }
    }
    else {
        // If the local partition hasn't finished recovery, buffer the request
        // until `restoreState()` drains it after recovery complete.
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": unable to send and rebuffering open queue request for "
            << context->queueContext()->uri();

        context->queueContext()->d_liveQInfo.d_pending.push_back(context);
    }
}

void ClusterQueueHelper::sendOpenQueueRequest(
    const OpenQueueContextSp& context)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(context);
    BSLS_ASSERT_SAFE(context->queueContext());

    QueueContext*   qcontext = context->queueContext();
    QueueLiveState& qinfo    = qcontext->d_liveQInfo;
    const int       pid      = qcontext->partitionId();

    BSLS_ASSERT_SAFE(isQueueAssigned(*(context->queueContext())));
    BSLS_ASSERT_SAFE(qinfo.d_id != bmqp::QueueId::k_UNASSIGNED_QUEUE_ID);
    BSLS_ASSERT_SAFE((d_cluster_p->isRemote() &&
                      d_clusterData_p->electorInfo().hasActiveLeader()) ||
                     (d_clusterState_p->hasActivePrimary(pid) &&
                      !d_clusterState_p->isSelfPrimary(pid)));
    // Either a remote cluster with active-node (ie, leader) or a cluster
    // member replica with active primary.

    if (bmqp::QueueUtil::isEmpty(context->d_handleParameters)) {
        BMQ_LOGTHROTTLE_INFO
            << "#INVALID_OPENQUEUE_REQ " << d_cluster_p->description()
            << ": Not sending openQueueRequest to "
            << d_clusterState_p->partition(pid)
                   .primaryNode()
                   ->nodeDescription()
            << "[context.d_handleParameters: " << context->d_handleParameters
            << ", reason: 'All read,write,admin counts are <= 0]";

        bmqp_ctrlmsg::Status failure(d_allocator_p);
        failure.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        failure.code()     = bmqt::GenericResult::e_INVALID_ARGUMENT;
        failure.message().assign("All read,write,admin counts are <= 0");

        finishOpening(context,
                      failure,
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());

        return;  // RETURN
    }

    StreamsMap::iterator subStreamIt = qinfo.d_subQueueIds.findBySubId(
        context->d_upstreamSubQueueId);

    SubQueueContext&          subQueueContext = subStreamIt->value();
    bmqt::GenericResult::Enum rc = bmqt::GenericResult::e_NOT_READY;

    if (subQueueContext.d_state == SubQueueContext::k_FAILED) {
        bmqp_ctrlmsg::Status failure(d_allocator_p);
        failure.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        failure.code()     = bmqt::GenericResult::e_REFUSED;
        failure.message().assign("Queue reopen has failed");

        finishOpening(context,
                      failure,
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());
        return;  // RETURN
    }

    if (subQueueContext.d_state == SubQueueContext::k_OPEN) {
        RequestSp request = d_cluster_p->requestManager().createRequest();
        bmqp_ctrlmsg::OpenQueue& openQueue =
            request->request().choice().makeOpenQueue();

        openQueue.handleParameters()       = context->d_handleParameters;
        openQueue.handleParameters().qId() = qinfo.d_id;

        // If we previously generated an upstream subQueueId, then set it here
        // before sending to upstream.
        if (context->d_upstreamSubQueueId !=
            bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID) {
            BSLS_ASSERT_SAFE(
                !context->d_handleParameters.subIdInfo().isNull());
            openQueue.handleParameters().subIdInfo().makeValue(
                context->d_handleParameters.subIdInfo().value());

            openQueue.handleParameters().subIdInfo().value().subId() =
                context->d_upstreamSubQueueId;
        }

        mqbnet::ClusterNode* targetNode = 0;
        if (d_cluster_p->isRemote()) {
            targetNode = d_clusterData_p->electorInfo().leaderNode();
        }
        else {
            targetNode = d_clusterState_p->partition(pid).primaryNode();

            if (d_cluster_p->isRaftEnabled()) {
                // For 'cancelOpenRequests'.
                request->setComponentId(
                    bmqp::RequestManagerComponentId::partitionRaft(pid));

                // For the check in 'onGetQueueHandleDispatched'.
                openQueue.primaryLeaseId() = currentGenCount(pid);
            }
        }
        BSLS_ASSERT_SAFE(targetNode);

        request->setResponseCb(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::onOpenQueueResponse,
                                  this,
                                  bdlf::PlaceHolders::_1,  // requestContext
                                  context,
                                  targetNode));

        bsls::TimeInterval timeoutMs;
        timeoutMs.setTotalMilliseconds(d_clusterData_p->clusterConfig()
                                           .queueOperations()
                                           .openTimeoutMs());

        rc = d_cluster_p->sendRequest(request, targetNode, timeoutMs);
    }

    if (rc == bmqt::GenericResult::e_SUCCESS) {
        // Success.  Update _upstream_ view on that particular subQueueId.

        bmqp::QueueUtil::mergeHandleParameters(&subQueueContext.d_parameters,
                                               context->d_handleParameters);
        ++subQueueContext.d_numOpenRequestsInFlight;

        subQueueContext.d_generationCount = currentGenCount(pid);
    }
    else {
        // Put back the context to the pending list so that it will get
        // re-processed later.
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Appending openQueue request for '" << qcontext->uri()
            << "' from '" << context->d_clientContext->description()
            << "' to pending contexts [" << context->d_handleParameters
            << "].";

        qcontext->d_liveQInfo.d_pending.push_back(context);
    }
}

bmqt::GenericResult::Enum ClusterQueueHelper::sendReopenQueueRequest(
    QueueContext*                                queueContext,
    SubQueueContext*                             subQueueContext,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle,
    int                                          numAttempts)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BSLS_ASSERT_SAFE(subQueueContext);
    BSLS_ASSERT_SAFE(queueContext);
    BSLS_ASSERT_SAFE(activeNode);
    BSLS_ASSERT_SAFE(cycle);

    RequestSp request = d_cluster_p->requestManager().createRequest();
    bmqp_ctrlmsg::OpenQueue& openQueue =
        request->request().choice().makeOpenQueue();

    // Make a copy of upstream parameters, and update the copy with correct
    // upstream queueId.
    openQueue.handleParameters()       = subQueueContext->d_parameters;
    openQueue.handleParameters().qId() = queueContext->d_liveQInfo.d_id;

    if (d_cluster_p->isRaftEnabled() && !d_cluster_p->isRemote()) {
        // For 'cancelOpenRequests'.  This is to avoid taking a success
        // response after the stream became 'k_CLOSED' on no primary (the
        // leaseId, and so the generation count, stays the same).
        request->setComponentId(bmqp::RequestManagerComponentId::partitionRaft(
            queueContext->partitionId()));

        // For the check in 'onGetQueueHandleDispatched'.
        openQueue.primaryLeaseId() = cycle->generationCount();
    }

    bmqt::GenericResult::Enum rc = bmqt::GenericResult::e_SUCCESS;

    if (bmqp::QueueUtil::isEmpty(openQueue.handleParameters())) {
        BMQ_LOGTHROTTLE_INFO
            << "#INVALID_REOPENQUEUE_REQ " << d_cluster_p->description()
            << ": Not sending ReopenQueueRequest to "
            << activeNode->nodeDescription()
            << "[request: " << request->request()
            << ", reason: 'All read,write,admin counts are <= 0]";

        rc = bmqt::GenericResult::e_INVALID_ARGUMENT;
    }
    else {
        request->setResponseCb(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::onReopenQueueResponse,
                                  this,
                                  bdlf::PlaceHolders::_1,  //  requestContext
                                  activeNode,
                                  cycle,
                                  numAttempts));

        bsls::TimeInterval timeoutMs;
        timeoutMs.setTotalMilliseconds(d_clusterData_p->clusterConfig()
                                           .queueOperations()
                                           .reopenTimeoutMs());
        rc = d_cluster_p->sendRequest(request, activeNode, timeoutMs);
    }
    if (rc == bmqt::GenericResult::e_SUCCESS) {
        const bsls::Types::Uint64 generationCount = cycle->generationCount();

        // Wait for 'onReopenQueueResponse' to decrement
        // 'd_numPendingReopenQueueRequests'
        BMQ_LOGTHROTTLE_INFO << "Sent ReopenQueue request "
                             << request->request() << " generationCount "
                             << generationCount;
        setStreamState(subQueueContext, SubQueueContext::k_REOPENING);
        subQueueContext->d_generationCount = generationCount;

        ++queueContext->d_liveQInfo.d_numReopenQueueRequests;
    }
    else {
        // Abort restore of the state: if the channel is no longer valid, we'll
        // wait for a new one to be active and will restart restoring the state
        // from the beginning.
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description() << ": Error while sending "
            << "ReopenQueue request: " << request->request() << ", rc: " << rc
            << ".";

        setStreamState(subQueueContext, SubQueueContext::k_CLOSED);
    }
    return rc;
}

void ClusterQueueHelper::onOpenQueueResponse(const RequestSp& requestContext,
                                             const OpenQueueContextSp& context,
                                             mqbnet::ClusterNode* responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(requestContext->request().choice().isOpenQueueValue());
    BSLS_ASSERT_SAFE(context);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": on OpenQueueResponse from "
                         << responder->nodeDescription() << ": "
                         << requestContext->response()
                         << ", for request: " << requestContext->request();

    const bmqt::GenericResult::Enum mainCode = requestContext->result();
    QueueContext*                   qcontext = context->queueContext();
    BSLS_ASSERT_SAFE(qcontext);
    QueueLiveState& qinfo = qcontext->d_liveQInfo;

    StreamsMap::iterator subStreamIt = qinfo.d_subQueueIds.findBySubIdSafe(
        context->d_upstreamSubQueueId);

    if (subStreamIt == qinfo.d_subQueueIds.end()) {
        // Close queue request before Open queue response

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": unknown subStream in OpenQueueResponse from "
            << responder->nodeDescription() << ": "
            << requestContext->response()
            << ", for request: " << requestContext->request();

        bmqp_ctrlmsg::Status status(d_allocator_p);

        status.category() = bmqp_ctrlmsg::StatusCategory::E_UNKNOWN;
        status.code()     = 0;
        status.message()  = "Close queue request before Open queue response";

        finishOpening(context,
                      status,
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());

        return;  // RETURN
    }

    SubQueueContext& subQueueContext = subStreamIt->value();

    BSLS_ASSERT_SAFE(subQueueContext.d_numOpenRequestsInFlight);

    --subQueueContext.d_numOpenRequestsInFlight;

    if (mainCode == bmqt::GenericResult::e_SUCCESS) {
        BSLS_ASSERT_SAFE(
            requestContext->response().choice().isOpenQueueResponseValue());

        const bmqp_ctrlmsg::OpenQueueResponse& response =
            requestContext->response().choice().openQueueResponse();

        BSLS_ASSERT_SAFE(bmqp::QueueUtil::extractAppId(
                             requestContext->request()
                                 .choice()
                                 .openQueue()
                                 .handleParameters()) == subStreamIt->appId());
        // Received a success openQueue, proceed with the next step.
        createQueue(context, response, responder);

        // 'k_CLOSED' blocks (and caches) Open requests.  It waits for all Open
        // responses before sending Reopen request.  Considering that the
        // trigger for reopening is a loss of upstream, there should be no
        // successful Open responses in this state.
        // Otherwise, we have a problem with double counting - first the
        // successful Open and then the Reopen.
        if (subQueueContext.d_state == SubQueueContext::k_CLOSED) {
            BMQ_LOGTHROTTLE_WARN
                << d_cluster_p->description()
                << ": unexpected CLOSED state upon OpenQueueResponse from "
                << responder->nodeDescription() << ": "
                << requestContext->response()
                << ", for request: " << requestContext->request();
            // Proceed with the created queue.
        }

        // 'createQueue' always calls 'onGetQueueHandle' which calls
        // 'finishOpening'.
        return;  // RETURN
    }

    const OpenQueueResponseReader reader(requestContext,
                                         d_cluster_p->isRemote());

    BSLS_ASSERT_SAFE(reader.isCanceled() || reader.isRefused() ||
                     requestContext->response().choice().isStatusValue());

    mqbnet::ClusterNode* otherThan = reader.canRetryNow() && reader.isRefused()
                                         ? responder
                                         : 0;

    // Rollback _upstream_ view on that particular subQueueId here due to
    // open queue failure response from upstream.  This is done even if the
    // request is retried, because if so, 'sendOpenQueueRequest' is invoked
    // again, which will update the view again after sending the request.

    bmqp::QueueUtil::subtractHandleParameters(&subQueueContext.d_parameters,
                                              context->d_handleParameters);

    if (!reader.canRetry() || d_cluster_p->isStopping()) {
        finishOpening(context,
                      requestContext->response().choice().status(),
                      0,
                      bmqp_ctrlmsg::OpenQueueResponse(),
                      mqbi::OpenQueueConfirmationCookieSp());

        // No need to reopen.
        return;  // RETURN
    }

    // Do retry if the state is k_OPEN && isQueuePrimaryAvailable
    bool retryNow = (subQueueContext.d_state == SubQueueContext::k_OPEN) &&
                    isQueuePrimaryAvailable(*qcontext, otherThan);

    BSLS_ASSERT_SAFE(isQueueAssigned(*qcontext));

    // We can't just put back the context and 'wait' for a partition
    // primary assignment because it is possible the primary assignment
    // already came before the peer's response; therefore, we just
    // retry with the currently known active primary, if any, or put
    // back to the pending contexts otherwise.  Note that current
    // primary could be self, that's why we call
    // 'processOpenQueueRequest' instead of 'sendOpenQueueRequest'
    // below.

    if (retryNow) {
        if (reader.canRetryNow()) {
            processOpenQueueRequest(context);
        }
        else {
            scheduleOpenQueueRetry(qcontext, context);
        }
    }
    else {
        // Buffer this Open request until Reopen response

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": buffering open queue request for "
                             << qcontext->uri();

        qcontext->d_liveQInfo.d_pending.push_back(context);
    }
}

void ClusterQueueHelper::onReopenQueueResponse(
    const RequestSp&                             requestContext,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle,
    int                                          numAttempts)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(requestContext->request().choice().isOpenQueueValue());
    BSLS_ASSERT_SAFE(cycle);
    BSLS_ASSERT_SAFE(0 < numAttempts);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Processing ReopenQueue "
                         << "response [attemptNumber: " << numAttempts
                         << ", request: " << requestContext->request()
                         << ", response: " << requestContext->response()
                         << "]";

    // By default, consider reopen result a success unless `e_CANCELED`

    const bmqp_ctrlmsg::OpenQueue& req =
        requestContext->request().choice().openQueue();
    const bmqp_ctrlmsg::QueueHandleParameters& reqParameters =
        req.handleParameters();
    const bmqt::Uri uri(reqParameters.uri());

    QueueContextMapIter it = d_queues.find(uri.canonical());
    if (it == d_queues.end()) {
        // Can occur if client requested to close the queue or queue was GC'ed
        // before Reopen response was received.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": ignoring ReopenQueueResponse for queue as it"
            << " no longer exists in the cluster state. Queue [" << uri
            << "], response: " << requestContext->response();

        return;  // RETURN
    }

    QueueContext*      queueContext = it->second.get();
    QueueLiveState&    qinfo        = queueContext->d_liveQInfo;
    const bsl::string  appId = bmqp::QueueUtil::extractAppId(reqParameters);
    const unsigned int upstreamSubQueueId = bmqp::QueueUtil::extractSubQueueId(
        reqParameters);
    StreamsMap::iterator sqit = qinfo.d_subQueueIds.findBySubIdSafe(
        upstreamSubQueueId);

    if (sqit == qinfo.d_subQueueIds.end()) {
        // REVISIT: This is the result of Close request in between
        // Reopen request and response.
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": ignoring ReopenQueueResponse for subQueue as it"
            << " no longer exists in the queue state. [uri: " << uri
            << ", upstreamSubQueueId: " << upstreamSubQueueId
            << "], response: " << requestContext->response();

        return;  // RETURN
    }

    SubQueueContext&          subQueueContext = sqit->value();
    const bsls::Types::Uint64 generationCount = cycle->generationCount();

    if (subQueueContext.d_generationCount != generationCount) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": ignoring stale ReopenQueueResponse for uri '" << uri
            << "' with upstreamSubQueueId: [" << upstreamSubQueueId
            << "], response: " << requestContext->response();

        return;  // RETURN
    }

    // Send Configure request first if any, and then pending Close requests
    bdlb::ScopeExitAny guard(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::finishReopening,
                              this,
                              queueContext,
                              sqit,
                              activeNode,
                              cycle));

    // Same upstream node, which means num pending request counter must be
    // non-zero.

    const OpenQueueResponseReader reader(requestContext,
                                         d_cluster_p->isRemote());

    if (!reader.isSuccess()) {
        // Can now process Close requests instead of caching them
        setStreamState(&subQueueContext, SubQueueContext::k_CLOSED);

        if (reader.isCanceled() || reader.isNotPrimary()) {
            // Connection to upstream has been lost, or the upstream is no
            // longer the primary.  'restoreState' sends a new Reopen request
            // to the new upstream.  Simply decrement the counter and return.
            // This is to avoid 'k_FAILED' (NACK of pending PUTs and refusal of
            // Open requests).

            cycle->setAsFailed();

            return;  // RETURN
        }

        // Request failed due to some other reason.
        if (!d_cluster_p->isRemote() ||
            d_clusterData_p->clusterConfig()
                    .queueOperations()
                    .reopenMaxAttempts() == numAttempts) {
            // Either we are in the cluster or we have exhausted max number of
            // attempts for reopen-queue request for this queue.  In either
            // case, alarm, perform any book-keeping and return.  This error is
            // non-recoverable.

            BMQTSK_ALARMLOG_ALARM("QUEUE_REOPEN_FAILURE")
                << d_cluster_p->description()
                << ": error while reopening queue [" << req
                << ", response: " << requestContext->response() << "]"
                << BMQTSK_ALARMLOG_END;

            // Mark the queue's subStream as 'not opened', so that queue
            // does not issue further reopen-queue request for it.

            BSLS_ASSERT_SAFE(sqit != qinfo.d_subQueueIds.end());
            BSLS_ASSERT_SAFE(sqit->appId() == appId);

            setStreamState(&subQueueContext, SubQueueContext::k_FAILED);

            // No need to send a configure-queue request for this queue.
            // Decrement the num pending reopen queue request counter though,
            // and inform if state has been restored.

            return;  // RETURN
        }

        if (d_cluster_p->isStopping()) {
            // Self is stopping.  Drop the response.
            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description()
                << ": Not retrying ReopenQueue  [reason: 'stopping'"
                << ", request: " << requestContext->request()
                << ", response: " << requestContext->response() << "]";

            return;  // RETURN
        }
        // Self node is proxy and we have not yet exhausted max number of
        // reopen-queue attempts.  Schedule a reopen-queue request after the
        // configured time interval.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": queue reopen-request failed. Request: "
            << requestContext->request()
            << ", error response: " << requestContext->response()
            << ". Attempt number was: " << numAttempts
            << ". Attempting again after "
            << d_clusterData_p->clusterConfig()
                   .queueOperations()
                   .reopenRetryIntervalMs()
            << " milliseconds.";

        bsls::TimeInterval after(bmqu::Time::nowMonotonicClock());
        after.addMilliseconds(d_clusterData_p->clusterConfig()
                                  .queueOperations()
                                  .reopenRetryIntervalMs());

        // Keep the state as 'k_CLOSED'.
        d_clusterData_p->scheduler().scheduleEvent(
            &subQueueContext.d_reopenRetryHandle,
            after,
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::onReopenQueueRetry,
                                  this,
                                  requestContext,
                                  activeNode,
                                  cycle,
                                  numAttempts));
        return;  // RETURN
    }

    if (d_cluster_p->isStopping()) {
        // Self is stopping.  Drop the response.
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": not sending a configure-queue request in response "
            << "to ReopenQueue response, for queue [" << uri
            << "], as self is stopping.";

        return;  // RETURN
    }

    // Queue has been successfully reopened;
    // send configure-queue request now.
    BSLS_ASSERT_SAFE(
        requestContext->response().choice().isOpenQueueResponseValue());
    BSLS_ASSERT_SAFE(sqit != qinfo.d_subQueueIds.end());
    BSLS_ASSERT_SAFE(appId == sqit->appId());

    BSLS_ASSERT_SAFE(subQueueContext.d_state == SubQueueContext::k_REOPENING);

    setStreamState(&subQueueContext, SubQueueContext::k_OPEN);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": queue successfully reopened ["
                         << requestContext->request() << "].";
}

void ClusterQueueHelper::onConfigureQueueResponse(
    const RequestSp&                                   requestContext,
    const bmqt::Uri&                                   uri,
    const bmqp_ctrlmsg::StreamParameters&              streamParameters,
    bsls::Types::Uint64                                generationCount,
    const mqbi::QueueHandle::HandleConfiguredCallback& callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    /// Irrespective of success or failure from upstream, we always treat
    /// configureQueue response as success.  A configureQueue request can
    /// fail due to various reasons like:
    /// (1) Upstream node crashes w/o processing the request.
    /// (2) Request times out at self node.
    /// (3) Upstream rejects request (due to reasons like "Unknown QueueId",
    ///     etc).
    /// (4) Other reasons
    ///
    /// It is safe (and important) to treat all of the above as success so
    /// that self's view of the queue and queue handle don't go out of sync.
    struct ScopeGuard {
        bmqp_ctrlmsg::Status                        d_status;
        mqbi::QueueHandle::HandleConfiguredCallback d_callback;
        bmqp_ctrlmsg::StreamParameters              d_streamParams;

        ScopeGuard(const mqbi::QueueHandle::HandleConfiguredCallback& callback,
                   const RequestSp&                      requestContext,
                   const bmqp_ctrlmsg::StreamParameters& streamParameters)
        : d_callback(callback)
        , d_streamParams(streamParameters)
        {
            if (requestContext->response().choice().isStatusValue()) {
                d_status = requestContext->response().choice().status();
            }
            else {
                d_status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
                d_status.code()     = 0;
            }
        }

        ~ScopeGuard()
        {
            if (d_callback) {
                d_callback(d_status, d_streamParams);
            }
        }

    } guard(callback, requestContext, streamParameters);

    if (d_cluster_p->isStopping()) {
        // Self is stopping.  Drop the response.
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Dropping (re)configureQueue response [reason: 'stopping'"
            << ", request: " << requestContext->request()
            << ", response: " << requestContext->response() << "]";
        return;  // RETURN
    }

    QueueContextMapIter it = d_queues.find(uri.canonical());
    if (it == d_queues.end()) {
        // Can occur if client requested to close the queue or queue was GC'ed
        // before Configure response was received.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": ignoring (re)configureQueueResponse for queue as"
            << " it no longer exists in the cluster state. Queue [" << uri
            << "], response: " << requestContext->response();
        return;  // RETURN
    }

    QueueContextSp&            queueContext = it->second;
    const bsl::string&         appId        = streamParameters.appId();
    StreamsMap::const_iterator itStream =
        queueContext->d_liveQInfo.d_subQueueIds.findByAppIdSafe(appId);

    if (itStream == queueContext->d_liveQInfo.d_subQueueIds.end()) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": ignoring (re)configureQueueResponse for queue as"
            << " the app is no longer open. Queue [" << uri
            << "], response: " << requestContext->response();
        return;  // RETURN
    }

    if (requestContext->response().choice().isStatusValue()) {
        // Must be a failure.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Received failed (re)configureQueueStream response:"
            << " [request: " << requestContext->request()
            << ", response: " << requestContext->response()
            << "], but will treat it as success.";
    }
    else {
        notifyQueue(queueContext.get(),
                    itStream->subId(),
                    generationCount,
                    true,
                    false);  // isWriterOnly
    }
}

void ClusterQueueHelper::onReopenQueueRetry(
    const RequestSp&                             requestContext,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle,
    int                                          numAttempts)
{
    // executed by *SCHEDULER* thread

    if (d_cluster_p->isStopping()) {
        return;  // RETURN
    }

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onReopenQueueRetryDispatched,
            this,
            requestContext,
            activeNode,
            cycle,
            numAttempts),
        d_cluster_p);
}

void ClusterQueueHelper::onReopenQueueRetryDispatched(
    const RequestSp&                             requestContext,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle,
    int                                          numAttempts)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(activeNode);
    BSLS_ASSERT_SAFE(cycle);
    BSLS_ASSERT_SAFE(0 < numAttempts);

    if (d_cluster_p->isStopping()) {
        return;  // RETURN
    }
    const bsls::Types::Uint64 generationCount = cycle->generationCount();

    if (activeNode != d_clusterData_p->electorInfo().leaderNode() ||
        generationCount != electorTerm()) {
        // Active node has changed or is the same but with a different
        // generation (i.e., old active node crashed, came back up and became
        // the active node for this proxy again).  No action needs to be taken
        // here.
        BMQ_LOGTHROTTLE_WARN
            << "#STALE_ACTIVE " << d_clusterData_p->identity().description()
            << ": not retrying ReopenQueue request as the upstream/active has "
            << "changed [requestActiveNode: "
            << (activeNode ? activeNode->nodeDescription() : "** null **")
            << ":" << generationCount << ", currentActiveNode: "
            << (d_clusterData_p->electorInfo().leaderNode()
                    ? d_clusterData_p->electorInfo()
                          .leaderNode()
                          ->nodeDescription()
                    : "** null **")
            << ":" << electorTerm()
            << ", request: " << requestContext->request() << "]";

        // Decrement the num pending counter.  Counter is not decremented when
        // a reopen-queue request is scheduled for a retry.  The counter is
        // also not decremented or reset to zero when the active node goes
        // down.

        return;  // RETURN
    }

    // Active node is unchanged, so following assert must not fire.

    // Issue reopen-queue request for the specified 'requestContext'.
    const bmqp_ctrlmsg::QueueHandleParameters& reqParameters =
        requestContext->request().choice().openQueue().handleParameters();
    const bsl::string&       uriStr = reqParameters.uri();
    bmqt::Uri                uri(uriStr);
    QueueContextMapConstIter it = d_queues.find(uri.canonical());
    if (it == d_queues.end()) {
        // Can this occur?

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": not retrying ReopenQueue request again for queue [" << uri
            << "], as queue doesn't exist in cluster state.";

        return;  // RETURN
    }

    const QueueContextSp& queueContext = it->second;
    if (!queueContext->d_liveQInfo.d_queue_sp) {
        // Can this occur?

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": not retrying ReopenQueue request for queue [" << uri
            << "], as queue instance has been deleted.";

        return;  // RETURN
    }

    if (!isQueueAssigned(*queueContext.get())) {
        // Can this occur?

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": not retrying ReopenQueue request for queue [" << uri
            << "], as queue is not assigned.";

        return;  // RETURN
    }
    const unsigned int upstreamSubQueueId = bmqp::QueueUtil::extractSubQueueId(
        reqParameters);
    QueueLiveState&      qinfo = queueContext->d_liveQInfo;
    StreamsMap::iterator sqit  = qinfo.d_subQueueIds.findBySubIdSafe(
        upstreamSubQueueId);

    if (sqit == qinfo.d_subQueueIds.end()) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": not retrying ReopenQueue request as it"
            << " no longer exists in the queue state. [uri: " << uri
            << ", upstreamSubQueueId: " << upstreamSubQueueId << "]";

        return;  // RETURN
    }

    SubQueueContext& subQueueContext = sqit->value();

    if (subQueueContext.d_state == SubQueueContext::k_CLOSED) {
        sendReopenQueueRequest(queueContext.get(),
                               &subQueueContext,
                               activeNode,
                               cycle,
                               numAttempts + 1);
    }
    // else, this retry must be cancelled
}

void ClusterQueueHelper::onOpenQueueConfirmationCookieReleased(
    mqbi::OpenQueueContext*                    value,
    const bmqp_ctrlmsg::QueueHandleParameters& handleParameters)
{
    // TBD: NOT REVIEWED
    // executed by *ANY* thread

    mqbi::QueueHandle* handle = value->d_handle;
    d_allocator_p->deleteObject(value);

    if (!handle) {
        // The openQueue was successfully processed.. nothing to do
        return;  // RETURN
    }

    // The openQueue was *NOT* successfully received and processed by the
    // requester (likely, the requester disappeared before the response came
    // in); but upstream was a success, so we need to rollback and issue a
    // closeQueue.

    BMQ_LOGTHROTTLE_ERROR
        << d_cluster_p->description()
        << ": OpenQueueConfirmationCookie released without "
        << "successful processing from the requester. Queue handle  "
        << "ptr [" << handle << "], client ptr [" << handle->client()
        << "], handle parameters: " << handleParameters << ".";

    // Roll back exactly 'handleParameters'.
    // Cannot drop the handle as it can have other substreams.
    handle->release(handleParameters,
                    false,
                    mqbi::QueueHandle::HandleReleasedCallback());
}

bool ClusterQueueHelper::createQueue(
    const OpenQueueContextSp&              context,
    const bmqp_ctrlmsg::OpenQueueResponse& openQueueResponse,
    mqbnet::ClusterNode*                   upstreamNode)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(context);
    BSLS_ASSERT_SAFE(context->d_domain_p);
    BSLS_ASSERT_SAFE(context->queueContext());

    QueueContext*   queueContext = context->queueContext();
    QueueLiveState& qinfo        = queueContext->d_liveQInfo;
    const int       pid          = queueContext->partitionId();
    const bool      isPrimary    = !d_cluster_p->isRemote() &&
                           d_clusterState_p->isSelfPrimary(pid);
    mqbi::Domain* domain = context->d_domain_p;

    mqbi::ClusterErrorCode::Enum result = mqbi::ClusterErrorCode::e_OK;
    bdlma::LocalSequentialAllocator<1024> la(d_allocator_p);
    bmqu::MemOutStream                    errorDescription(&la);

    bool isReady = true;

    if (isPrimary) {
        // Make sure the Cluster state and the domain config agrees.
        // If there are missing/extra Apps, repair the Cluster state with a
        // QueueUpdateAdvisory and wait for 'onQueueUpdated' to continue to
        // 'registerQueue'.

        bsl::vector<bsl::string> added(d_allocator_p);
        bsl::vector<bsl::string> removed(d_allocator_p);

        match(&added,
              &removed,
              *queueContext->d_stateQInfo_sp,
              domain->config()->mode());

        if (!removed.empty() || !added.empty()) {
            // Apps drifted from the domain config.  Park and wait for the CSL
            // to be reconciled; 'onQueueUpdated' resumes this via
            // 'processPendingContexts'.  The primary never proposes the update
            // itself; reconciliation is leader-driven ('onDomainReconfigured'
            // for a live change, 'reconcileLeaderQueuesAppIds' on becoming the
            // active leader).
            queueContext->d_liveQInfo.d_pending.push_back(context);

            return false;  // RETURN
        }

        // Registers if anything is missing, and self-dedups: a concurrent
        // open, or one replayed by 'onQueueStorageReady', will not propose a
        // second QueueOp for a registration that has not committed yet.
        isReady = d_storageManager_p->registerQueue(
            queueContext->uri(),
            queueContext->key(),
            pid,
            queueContext->d_stateQInfo_sp->appInfos(),
            domain);
    }
    else if (!d_cluster_p->isRemote()) {
        isReady = d_storageManager_p->hasStorage(queueContext->uri(), pid);
    }

    if (!isReady) {
        QueueLiveState::StoragePendingContext pendingContext;
        pendingContext.d_context           = context;
        pendingContext.d_openQueueResponse = openQueueResponse;
        pendingContext.d_upstreamNode      = upstreamNode;
        pendingContext.d_generationCount   = currentGenCount(pid);
        qinfo.d_storagePendingContexts.push_back(pendingContext);

        const bsl::string appId(
            bmqp::QueueUtil::extractAppId(context->d_handleParameters),
            d_allocator_p);

        BALL_LOG_INFO << d_cluster_p->description()
                      << ": parking createQueue for '" << queueContext->uri()
                      << "' (app '" << appId
                      << "') until local queue storage and its Apps are "
                      << "ready";

        return false;  // RETURN -- parked; no response sent (yet)
    }

    const bmqp_ctrlmsg::QueueHandleParameters& parameters =
        openQueueResponse.originalRequest().handleParameters();
    const unsigned int upstreamQueueId = parameters.qId();

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": createQueue called [upstreamQueueId: "
                         << upstreamQueueId
                         << ", openQueueResponse: " << openQueueResponse
                         << ", context.d_handleParameters: "
                         << context->d_handleParameters << "]";

    mqbi::OpenQueueConfirmationCookieSp confirmationCookie(
        new (*d_allocator_p) mqbi::OpenQueueContext(),
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onOpenQueueConfirmationCookieReleased,
            this,
            bdlf::PlaceHolders::_1,  // queue handle*
            context->d_handleParameters),
        d_allocator_p);

    bsl::shared_ptr<mqbi::Queue> queue = createQueueFactory(errorDescription,
                                                            *context,
                                                            openQueueResponse);

    if (queue) {
        ++qinfo.d_numHandleCreationsInProgress;

        if (bmqt::QueueFlagsUtil::isWriter(parameters.flags()) &&
            !bmqt::QueueFlagsUtil::isReader(parameters.flags())) {
            // Writer's configure request gets optimized out so notify the
            // queue now.

            notifyQueue(queueContext,
                        bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID,
                        currentGenCount(pid),
                        true,   // isOpen
                        true);  // isWriterOnly
        }

        // 'assignUpstreamSubqueueId' is the authority, and every path here has
        // been through it: the three branches of 'processOpenQueueRequest',
        // the 'd_pending' drain which re-enters it, and the
        // 'd_storagePendingContexts' replay which reuses the same context.
        // The id also reaches 'parameters' for a replica, since
        // 'sendOpenQueueRequest' writes it into the request the response
        // echoes back, but not for a primary, which sends no request.
        BSLS_ASSERT_SAFE(context->d_upstreamSubQueueId !=
                         bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID);

        const unsigned int upstreamSubQueueId = context->d_upstreamSubQueueId;

        queue->getHandle(
            confirmationCookie,
            context->d_clientContext,
            context->d_handleParameters,
            upstreamSubQueueId,
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::onGetQueueHandle,
                                  this,
                                  bdlf::PlaceHolders::_1,  // status
                                  bdlf::PlaceHolders::_2,  // handle
                                  context,
                                  openQueueResponse,
                                  confirmationCookie));

        return true;  // RETURN
    }
    // Fall through to the failure handling.
    result = mqbi::ClusterErrorCode::e_UNKNOWN;

    // Failed to update Apps or to create/register the queue.
    bmqp_ctrlmsg::Status status(d_allocator_p);
    status.category() = bmqp_ctrlmsg::StatusCategory::E_UNKNOWN;
    status.code()     = result;
    status.message().assign(errorDescription.str().data(),
                            errorDescription.str().length());

    // Explicitly call the callback with the status
    onGetQueueHandle(status,
                     0,
                     context,
                     openQueueResponse,
                     mqbi::OpenQueueConfirmationCookieSp());

    if (isPrimary) {
        // No further cleanup required.
        return false;  // RETURN
    }

    // Self node is either a replica or a proxy.  In both cases, we need to
    // rollback i.e., send a close-queue request upstream.

    BSLS_ASSERT_SAFE(upstreamNode);

    // Update _upstream_ view on that particular subQueueId
    StreamsMap::iterator subStreamIt = qinfo.d_subQueueIds.findBySubId(
        context->d_upstreamSubQueueId);

    subtractCounters(&qinfo, parameters, subStreamIt);
    sendCloseQueueRequest(parameters,
                          mqbi::Cluster::HandleReleasedCallback(),
                          upstreamNode);
    return false;
}

bsl::shared_ptr<mqbi::Queue> ClusterQueueHelper::createQueueFactory(
    bsl::ostream&                          errorDescription,
    const OpenQueueContext&                context,
    const bmqp_ctrlmsg::OpenQueueResponse& openQueueResponse)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(context.d_domain_p);

    QueueContext* queueContext = context.queueContext();

    BSLS_ASSERT_SAFE(isQueueAssigned(*queueContext));
    BSLS_ASSERT_SAFE(context.d_domain_p);

    const int pid = queueContext->partitionId();
    if (!d_cluster_p->isRemote()) {
        BSLS_ASSERT_SAFE(d_clusterState_p->hasActivePrimary(pid));
    }

    // Queue already created, reuse it.
    if (queueContext->d_liveQInfo.d_queue_sp) {
        return queueContext->d_liveQInfo.d_queue_sp;  // RETURN
    }

    // Domain is already aware of the queue, reuse it.
    bsl::shared_ptr<mqbi::Queue> iQueueSp;
    if (context.d_domain_p->lookupQueue(&iQueueSp, queueContext->uri()) == 0) {
        /// In rare situations we call `resetButKeepPending` and
        /// `d_liveQInfo->d_queue_sp` is reset, but the corresponding domain
        /// still contains a shared_ptr to this queue.
        /// We must restore `d_queue_sp` from the domain.
        queueContext->d_liveQInfo.d_queue_sp = iQueueSp;
        return iQueueSp;  // RETURN
    }

    const bool isPrimary = !d_cluster_p->isRemote() &&
                           d_clusterState_p->isSelfPrimary(pid);

    // Every queue gets an id of this node's own, primary or not.  A local one
    // has no upstream to use it against, but it outlives the role: the id has
    // to be there, already allocated, the moment primaryship moves away and
    // the queue converts to remote on the partition's thread.
    if (queueContext->d_liveQInfo.d_id ==
        bmqp::QueueId::k_UNASSIGNED_QUEUE_ID) {
        queueContext->d_liveQInfo.d_id = getNextQueueId();
    }

    // Create the queue
    bsl::shared_ptr<mqbblp::Queue> queueSp(
        new (*d_allocator_p) Queue(queueContext->uri(),
                                   queueContext->d_liveQInfo.d_id,
                                   queueContext->key(),
                                   queueContext->partitionId(),
                                   context.d_domain_p,
                                   d_storageManager_p,
                                   d_clusterData_p->resources(),
                                   &d_clusterData_p->miscWorkThreadPool(),
                                   openQueueResponse.routingConfiguration(),
                                   d_allocator_p),
        d_allocator_p);

    // Create Local/Remote queue flavor
    if (!isPrimary) {
        queueSp->createRemote(
            openQueueResponse.deduplicationTimeMs(),
            d_clusterData_p->clusterConfig().queueOperations().ackWindowSize(),
            &d_clusterData_p->stateSpPool());
    }
    else {
        // This is the primary of the queue.

        BSLS_ASSERT_SAFE(d_clusterState_p->isSelfActivePrimary(pid));

        queueSp->createLocal();

        // Queue must have been registered with storage manager before
        // registering it with the domain, otherwise Queue.configure() will
        // fail.
    }

    // Register this queue to the dispatcher.
    if (d_cluster_p->isRemote()) {
        d_cluster_p->dispatcher()->registerClient(
            queueSp.get(),
            mqbi::DispatcherClientType::e_QUEUE);
    }
    else {
        d_cluster_p->dispatcher()->registerClient(
            queueSp.get(),
            mqbi::DispatcherClientType::e_QUEUE,
            d_storageManager_p->processorForPartition(
                queueContext->partitionId()));
    }

    // Configure the queue
    bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
    bmqu::MemOutStream                    error(&localAllocator);

    int rc = queueSp->configure(&error,
                                false,  // isReconfigure
                                true);  // wait

    /// `mqbi::Queue::configure` might have set a queue raw pointer in the
    /// corresponding storage.  Make sure we unset this if we exit the scope
    /// on error.

    bdlb::ScopeExitAny queuePtrGuard(bdlf::BindUtil::bindS(d_allocator_p,
                                                           &mqbi::Queue::close,
                                                           queueSp.get(),
                                                           VoidFunctor()));

    if (rc != 0) {
        // Queue.configure() failed.
        BMQ_LOGTHROTTLE_ERROR << "Failure configuring queue '"
                              << queueContext->uri() << "': " << error.str()
                              << ".";

        errorDescription << error.str();

        // Discard the queue.
        return 0;  // RETURN
    }

    if (context.d_domain_p->registerQueue(queueSp) != 0) {
        // Discard the queue.
        return 0;  // RETURN
    }

    queueContext->d_liveQInfo.d_queue_sp = queueSp;

    d_queuesById[queueContext->d_liveQInfo.d_id] = queueContext;

    if (!d_cluster_p->isRemote()) {
        d_clusterState_p->updatePartitionNumActiveQueues(
            queueContext->partitionId(),
            1);
    }

    /// Success: no need to unset queue raw pointer.
    queuePtrGuard.release();

    return queueSp;
}

void ClusterQueueHelper::onHandleReleased(
    const bsl::shared_ptr<mqbi::QueueHandle>& handle,
    const mqbi::QueueHandleReleaseResult&     result,
    const bmqp_ctrlmsg::ControlMessage&       request,
    mqbc::ClusterNodeSession*                 requester)
{
    // executed by the *QUEUE* dispatcher thread

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onHandleReleasedDispatched,
                              this,
                              handle,
                              result,
                              request,
                              requester),
        d_cluster_p);
}

void ClusterQueueHelper::onHandleReleasedDispatched(
    const bsl::shared_ptr<mqbi::QueueHandle>& handle,
    const mqbi::QueueHandleReleaseResult&     result,
    const bmqp_ctrlmsg::ControlMessage&       request,
    mqbc::ClusterNodeSession*                 requester)
{
    // executed by the *CLUSTER* dispatcher thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::QueueHandleParameters& handleParameters =
        request.choice().closeQueue().handleParameters();
    const bmqp_ctrlmsg::SubQueueIdInfo& subStreamInfo =
        bmqp::QueueUtil::extractSubQueueInfo(handleParameters);
    const unsigned int queueId = handleParameters.qId();

    // Delete the stream if fully released.

    if (result.hasNoHandleClients() || result.isHandleStreamEmpty()) {
        // Expect `handle` to be non-empty with these values in `result`
        BSLS_ASSERT_SAFE(handle);

        // An event that may need erasing stream(s)
        CNSQueueHandleMapIter it = requester->queueHandles().find(queueId);
        if (it != requester->queueHandles().end()) {
            // Erase handle.  First erase the subQueueId

            CNSStreamsMap& cnsSubQueueIds = it->second.d_subQueueInfosMap;
            CNSStreamsMap::const_iterator sqiIter =
                cnsSubQueueIds.findBySubIdSafe(subStreamInfo.subId());

            BSLS_ASSERT_SAFE(sqiIter != cnsSubQueueIds.end());

            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description() << ": "
                << requester->description() << ": Deleting subStream "
                << sqiIter->appId() << "[subId: " << sqiIter->subId()
                << ", queue: '" << handle->queue()->uri().asString()
                << "', queueId: " << queueId << "]";

            cnsSubQueueIds.erase(sqiIter);

            if (result.hasNoHandleClients()) {
                requester->queueHandles().erase(it);
                BMQ_LOGTHROTTLE_INFO << d_cluster_p->description() << ": "
                                     << requester->description()
                                     << ": Deleted handle [queue: '"
                                     << handle->queue()->uri().asString()
                                     << "', id: " << queueId << "]";
            }
        }
        else {
            BMQ_LOGTHROTTLE_ERROR << d_cluster_p->description() << ": "
                                  << requester->description()
                                  << ": Unable to delete handle with '"
                                  << handle->queue()->uri().asString()
                                  << "' [reason: id " << queueId
                                  << " not found]";
        }
    }

    bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
    bmqp_ctrlmsg::ControlMessage          response(&localAllocator);

    response.rId() = request.rId();
    response.choice().makeCloseQueueResponse();

    d_clusterData_p->messageTransmitter().sendMessage(
        response,
        requester->clusterNode());
    // Release the handle's ptr in the queue's context to guarantee that the
    // handle will be destroyed after all ongoing queue events are handled.
    // E.g. clearClientDispatched.
    // Releasing the handle in the queue's thread allows to keep the handle
    // alive until the check is complete.

    if (handle) {
        // We might call this callback with empty `handle`,
        // no need to keep it alive in dispatcher in this case
        handle->queue()->dispatcher()->execute(
            bdlf::BindUtil::bindS(d_allocator_p, &handleHolderDummy, handle),
            handle->queue(),
            mqbi::DispatcherEventType::e_DISPATCHER);
    }
}

void ClusterQueueHelper::onHandleConfigured(
    const bmqp_ctrlmsg::Status&           status,
    const bmqp_ctrlmsg::StreamParameters& streamParameters,
    const bmqp_ctrlmsg::ControlMessage&   request,
    mqbc::ClusterNodeSession*             requester)
{
    // executed by *ANY* thread

    // Make sure the response is out; otherwise inline PUSH (in queue thread)
    // can get to the channel before the response.

    // 'synchronize' (Queue with the Cluster) would result in a dead-lock if
    // 'Queue::configure' synchronizes Cluster with Queue.

    bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
    bmqp_ctrlmsg::ControlMessage          response(&localAllocator);

    response.rId() = request.rId();

    if (bmqp_ctrlmsg::StatusCategory::E_SUCCESS != status.category()) {
        response.choice().makeStatus(status);
    }
    else {
        // Populate the ConfigureQueueStreamResponse's original 'request' with
        // the queueId and the configured stream parameters
        unsigned int qId;

        if (request.choice().isConfigureQueueStreamValue()) {
            bmqp_ctrlmsg::ConfigureQueueStream& configureQueueStream =
                response.choice().makeConfigureQueueStreamResponse().request();

            qId = request.choice().configureQueueStream().qId();
            configureQueueStream.qId() = qId;

            bmqp::ConversionUtil::convert(
                &configureQueueStream.streamParameters(),
                streamParameters,
                request.choice()
                    .configureQueueStream()
                    .streamParameters()
                    .subIdInfo());
        }
        else {
            bmqp_ctrlmsg::ConfigureStream& configureStream =
                response.choice().makeConfigureStreamResponse().request();

            qId = request.choice().configureStream().qId();

            configureStream.qId() = qId;

            configureStream.streamParameters() = streamParameters;
        }

        // Need to rebuild Subscriptions in the Cluster thread.
        d_cluster_p->dispatcher()->execute(
            bdlf::BindUtil::bind(
                &ClusterQueueHelper::onHandleConfiguredDispatched,
                this,
                qId,
                streamParameters,
                requester),
            d_cluster_p);
    }

    d_clusterData_p->messageTransmitter().sendMessageSafe(
        response,
        requester->clusterNode());
}

void ClusterQueueHelper::onHandleConfiguredDispatched(
    int                                   qId,
    const bmqp_ctrlmsg::StreamParameters& streamParameters,
    mqbc::ClusterNodeSession*             requester)
{
    // executed by the *CLUSTER* dispatcher thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Need to rebuild Subscriptions
    CNSQueueHandleMap::iterator it = requester->queueHandles().find(qId);
    if (it == requester->queueHandles().end()) {
        // Failure.

        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << ": Received configureStream response from ["
                             << requester->description()
                             << "] for a queue with unknown Id (" << qId
                             << ").";
    }
    else {
        it->second.d_subQueueInfosMap.addSubscriptions(streamParameters);
    }
}

void ClusterQueueHelper::onGetDomain(
    const bmqp_ctrlmsg::Status&         status,
    mqbi::Domain*                       domain,
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbc::ClusterNodeSession*           requester,
    const int                           requesterId)
{
    // executed by *ANY* thread

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onGetDomainDispatched,
                              this,
                              status,
                              domain,
                              request,
                              requester,
                              requesterId),
        d_cluster_p);
}

void ClusterQueueHelper::onGetDomainDispatched(
    const bmqp_ctrlmsg::Status&         status,
    mqbi::Domain*                       domain,
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbc::ClusterNodeSession*           requester,
    const int                           requesterId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(request.choice().isOpenQueueValue());
    BSLS_ASSERT_SAFE(d_cluster_p->isClusterMember());

    if (status.category() != bmqp_ctrlmsg::StatusCategory::E_SUCCESS) {
        // Failed to get the domain
        BALL_LOG_WARN << d_cluster_p->description()
                      << ": Error while opening domain when processing peer "
                      << "openQueueRequest [requester: "
                      << requester->description() << ", request: " << request
                      << ", error: '" << status << "']";

        // Send an error response
        bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
        bmqp_ctrlmsg::ControlMessage          response(&localAllocator);

        response.rId() = request.rId();
        response.choice().makeStatus(status);

        d_clusterData_p->messageTransmitter().sendMessage(
            response,
            requester->clusterNode());

        return;  // RETURN
    }

    const bmqp_ctrlmsg::QueueHandleParameters& handleParams =
        request.choice().openQueue().handleParameters();

    //  CQH::processPeerOpenQueueRequest  QueueSessionManager::processOpenQueue
    //               |                     |
    //               V                     V
    //              DomainFactory::createDomain
    //               |                     |
    //               V                     V
    //      CQH::onGetDomain          QueueSessionManager::onDomainOpenCb
    //               |                     |
    //               V                     |
    //      CQH::onGetDomainDispatched     |
    //                       |             |
    //                       V             V
    //                      Domain::openQueue
    //                              |
    //                              V
    //                          Cluster::openQueue
    //                                  |
    //                                  V
    //                              CQH::openQueue
    //                                      |
    //                                      V
    //                                  Queue::getHandle
    //                                      |
    //                                      V
    //                              CQH::onGetQueueHandle
    //                                  |
    //                                  V
    //                      Domain::onOpenQueueResponse
    //                        |                  |
    //                        V                  V
    //  CQH::onGetQueueHandleDispatched     QueueSessionManager::onQueueOpenCb
    //

    domain->openQueue(
        bmqt::Uri(handleParams.uri()),
        requester->handleRequesterContext(),
        handleParams,
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onGetQueueHandleDispatched,
                              this,
                              bdlf::PlaceHolders::_1,  // status
                              bdlf::PlaceHolders::_2,  // queueHandle
                              bdlf::PlaceHolders::_3,  // openQueueResp
                              bdlf::PlaceHolders::_4,  // confCookie
                              request,
                              requester,
                              requesterId));
}

void ClusterQueueHelper::onGetQueueHandle(
    const bmqp_ctrlmsg::Status&                status,
    mqbi::QueueHandle*                         queueHandle,
    const OpenQueueContextSp&                  context,
    const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
    const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie)
{
    // executed by *ANY* thread

    BSLS_ASSERT_SAFE(context);

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::finishOpening,
                              this,
                              context,
                              status,
                              queueHandle,
                              openQueueResponse,
                              confirmationCookie),
        d_cluster_p);
}

void ClusterQueueHelper::onGetQueueHandleDispatched(
    const bmqp_ctrlmsg::Status&                status,
    mqbi::QueueHandle*                         queueHandle,
    const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
    const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie,
    const bmqp_ctrlmsg::ControlMessage&        request,
    mqbc::ClusterNodeSession*                  requester,
    const int                                  requesterId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(request.choice().isOpenQueueValue());
    BSLS_ASSERT_SAFE(d_cluster_p->isClusterMember());

    if (requesterId != requester->handleRequesterContext()->requesterId() ||
        requester->nodeStatus() == bmqp_ctrlmsg::NodeStatus::E_UNAVAILABLE) {
        // Either a new instance of the peer is up, or old instance is no
        // longer available (ie, channel with old instance went down but has
        // not been re-established).  In either case, we need to rollback this
        // open-queue operation to ensure consistency.  We simply don't reset
        // the 'confirmationCookie'.  We also don't send a response.  This
        // logic takes care of both success and failure of this open-queue
        // result.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Rolling back open-queue result: " << status
            << " for request: " << request.choice().openQueue()
            << ", from peer: " << requester->clusterNode()->nodeDescription()
            << ", because either the peer is down, or new instance "
            << "of the peer has come up. Peer node status: "
            << requester->nodeStatus()
            << ", initial requesterId: " << requesterId
            << ", current requesterId: "
            << requester->handleRequesterContext()->requesterId() << ".";
        return;  // RETURN
    }

    bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
    if (status.category() != bmqp_ctrlmsg::StatusCategory::E_SUCCESS) {
        // Failed to create the queue (might be because we no longer are the
        // primary, ...), simply forward that failure to the requester (which
        // is a cluster member peer), and it will properly handle the failure
        // by retrying once it can (i.e., once the queue has been assigned,
        // primary has been chosen, ...).

        bmqp_ctrlmsg::ControlMessage response(&localAllocator);

        response.rId() = request.rId();
        response.choice().makeStatus(status);

        d_clusterData_p->messageTransmitter().sendMessage(
            response,
            requester->clusterNode());

        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(queueHandle);
    BSLS_ASSERT_SAFE(confirmationCookie);  // in case of success, the cookie
                                           // must be a valid shared_ptr
    BSLS_ASSERT_SAFE(confirmationCookie->d_handle);

    if (d_cluster_p->isRaftEnabled()) {
        const int                 pid = queueHandle->queue()->partitionId();
        const bsls::Types::Uint64 leaseId =
            request.choice().openQueue().primaryLeaseId();

        if (!d_clusterState_p->isSelfPrimary(pid) ||
            (leaseId != 0 &&
             leaseId != d_clusterState_p->partition(pid).primaryLeaseId())) {
            // Self is not the primary under the leaseId in the request.  Roll
            // back by not resetting the 'confirmationCookie', and refuse.
            // This is to avoid keeping the requester's handle on a node other
            // than the current primary, which receives the requester's
            // 'configureStream' and 'closeQueue' requests (and counting the
            // request twice when the requester sends the request again to the
            // current primary).
            BMQ_LOGTHROTTLE_WARN
                << d_cluster_p->description()
                << ": Rolling back open-queue result for request: "
                << request.choice().openQueue() << ", from peer: "
                << requester->clusterNode()->nodeDescription()
                << ", because self is not the primary under leaseId "
                << leaseId << " [partitionId: " << pid << ", primary: "
                << d_clusterState_p->partition(pid).primaryNodeId()
                << ", primaryLeaseId: "
                << d_clusterState_p->partition(pid).primaryLeaseId() << "].";

            bmqp_ctrlmsg::ControlMessage response(&localAllocator);
            response.rId() = request.rId();

            bmqp_ctrlmsg::Status& failure = response.choice().makeStatus();
            failure.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
            failure.code()     = mqbi::ClusterErrorCode::e_NOT_PRIMARY;
            failure.message()  = "Not the primary";

            d_clusterData_p->messageTransmitter().sendMessage(
                response,
                requester->clusterNode());

            return;  // RETURN
        }
    }

    // Update the cookie to point to a null queue handle, which indicates that
    // 'requester' has successfully received and processed the open-queue
    // response.

    confirmationCookie->d_handle = 0;
    // Indicate proper response of the queueHandle

    const bmqp_ctrlmsg::OpenQueue& openQueue = request.choice().openQueue();
    const bmqp_ctrlmsg::QueueHandleParameters& handleParams =
        openQueue.handleParameters();
    const unsigned int queueId = handleParams.qId();

    CNSQueueHandleMapIter iter = requester->queueHandles().find(queueId);
    if (iter != requester->queueHandles().end()) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Reused handle when processing peer "
            << "openQueueRequest [requester: " << requester->description()
            << ", request: " << request << ", requesterId: " << requesterId
            << "].";

        BSLS_ASSERT_SAFE(queueHandle == iter->second.d_handle_p);

        CNSStreamsMap::const_iterator subQueueIter =
            iter->second.d_subQueueInfosMap.findByHandleParameters(
                handleParams);

        if (subQueueIter == iter->second.d_subQueueInfosMap.end()) {
            // New subStream for this queueHandle
            mqbc::ClusterNodeSession::SubQueueInfo subQueueInfo;
            subQueueInfo.d_clientStats_sp = confirmationCookie->d_stats_sp;

            iter->second.d_subQueueInfosMap.insert(handleParams, subQueueInfo);
        }
    }
    else {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Inserting handle to nodeSession, when processing "
            << "peer openQueueRequest [requester: " << requester->description()
            << ", request: " << request << ", requesterId: " << requesterId
            << "].";

        CNSQueueState queueContext;
        queueContext.d_handle_p = queueHandle;

        CNSSubQueueInfo subQueueInfo;
        subQueueInfo.d_clientStats_sp = confirmationCookie->d_stats_sp;

        queueContext.d_subQueueInfosMap.insert(handleParams, subQueueInfo);

        requester->queueHandles()[queueId] = queueContext;
    }

    // Send success response
    bmqp_ctrlmsg::ControlMessage response(&localAllocator);

    response.choice()
        .makeOpenQueueResponse(openQueueResponse)
        .originalRequest() = openQueue;
    response.rId()         = request.rId();

    d_clusterData_p->messageTransmitter().sendMessage(
        response,
        requester->clusterNode());
}

void ClusterQueueHelper::notifyQueue(QueueContext*       queueContext,
                                     unsigned int        upstreamSubQueueId,
                                     bsls::Types::Uint64 generationCount,
                                     bool                isOpen,
                                     bool                isWriterOnly)
{
    mqbi::Queue* queue = queueContext->d_liveQInfo.d_queue_sp.get();
    if (queue == 0) {
        return;  // RETURN
    }

    if (isOpen) {
        if (generationCount == 0) {
            BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                                 << ": has deconfigured queue ["
                                 << queueContext->uri() << "], subStream id ["
                                 << upstreamSubQueueId << "]";
        }
        else {
            queue->dispatcher()->execute(
                bdlf::BindUtil::bindS(d_allocator_p,
                                      &mqbi::Queue::onOpenUpstream,
                                      queue,
                                      generationCount,
                                      upstreamSubQueueId,
                                      isWriterOnly),
                queue);
        }
    }
    else {
        queue->dispatcher()->execute(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &mqbi::Queue::onOpenFailure,
                                  queue,
                                  upstreamSubQueueId),
            queue);
    }
}

void ClusterQueueHelper::reconfigureCallback(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::Status& status,
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::StreamParameters& streamParameters,
    BSLA_MAYBE_UNUSED const bsl::shared_ptr<PartitionReopenCycle>& cycle)
{
    // TODO: consider success even before reconfigure response
}

void ClusterQueueHelper::configureQueueDispatched(
    const bmqt::Uri&                                   uri,
    unsigned int                                       queueId,
    unsigned int                                       upstreamSubQueueId,
    const bmqp_ctrlmsg::StreamParameters&              streamParameters,
    const mqbi::QueueHandle::HandleConfiguredCallback& callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (d_isShutdownLogicOn) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Shutting down and skipping configure queue [: " << uri
            << "], queueId: " << queueId
            << ", stream parameters: " << streamParameters;
        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            status.message()  = "Shutting down.";
            callback(status, streamParameters);
        }

        return;  // RETURN
    }

    QueueContextMapIter queueContextIt = d_queues.find(uri);

    if (queueContextIt == d_queues.end()) {
        // This can occur in this scenario: self node sent a reopen-queue
        // request to upstream, which failed for some reason.  Queue was
        // eventually gc'd by the primary, and thus, self node removed queue's
        // entry from 'd_queues` data structure (with a "still non zero
        // handles associated with the queue" warning).  Eventually the
        // downstream client went down, and self node attempted to configure/
        // close/drop the queue handle, and we end up here.  See similar note
        // in 'releaseQueueDispatched'.

        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Attempting to configure handle for a non-existing"
            << " queue [" << uri << "], queueId: " << queueId
            << ", stream parameters: " << streamParameters;

        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() =
                bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT;
            status.code() = -1;
            status.message() =
                "Attempting to configure queue handle for non-existent queue.";
            callback(status, streamParameters);
        }

        return;  // RETURN
    }

    QueueContext*   queueContext = queueContextIt->second.get();
    QueueLiveState& qinfo        = queueContext->d_liveQInfo;

    BSLS_ASSERT_SAFE(queueContext);
    BSLS_ASSERT_SAFE(isQueueAssigned(*queueContext));

    StreamsMap::iterator iter = qinfo.d_subQueueIds.findBySubIdSafe(
        upstreamSubQueueId);
    if (iter == qinfo.d_subQueueIds.end()) {
        // SubStream got deleted because of outgoing close request(s) but
        // before close response(s), the handle drops and tries to send
        // deconfigure request.
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Attempting to configure handle for a non-existing"
            << " subStream id [" << upstreamSubQueueId << "], queue [" << uri
            << "], stream parameters: " << streamParameters;
        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() =
                bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT;
            status.code()    = -1;
            status.message() = "Attempting to configure queue handle for "
                               "non-existent subStream.";
            callback(status, streamParameters);
        }
        return;  // RETURN
    }

    // If reopen previously failed, should not send configure queue request.
    SubQueueContext::Enum state = iter->value().d_state;

    if (state != SubQueueContext::k_OPEN) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": For a 'configureHandle' request, indicating success even"
            << " though the upstream state is not OPEN (" << state
            << "). Queue [" << uri << "], queueId [" << queueId
            << "], stream parameters: " << streamParameters;
        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            // REVISIT: why 'E_SUCCESS' when 'hasReopenFailed'?
            status.code() = 0;
            callback(status, streamParameters);
        }
        return;  // RETURN
    }

    const int            pid        = queueContext->partitionId();
    mqbnet::ClusterNode* targetNode = 0;
    bsls::Types::Uint64  genCount   = 0;

    if (!d_cluster_p->isRemote()) {
        targetNode = d_clusterState_p->partition(pid).primaryNode();
        genCount   = d_clusterState_p->partition(pid).primaryLeaseId();
    }
    else {
        targetNode = d_clusterData_p->electorInfo().leaderNode();
        genCount   = electorTerm();
    }

    if (0 == targetNode ||
        (!d_cluster_p->isRemote() && d_clusterState_p->isSelfPrimary(pid))) {
        // Either there is no current primary/active-node or self is primary.
        // If self is primary, this routine should not have been invoked at
        // self node, but since everything is async, it's possible that self
        // node was a replica when this routine was scheduled to be invoked.
        // In any case, we simply indicate success via 'callback'.  Self node
        // will advertise correct stream parameters when an upstream node
        // eventually comes up.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": For a 'configureHandle' request, indicating success even"
            << " though there is currently no upstream (or self is primary)."
            << " Queue [" << uri << "], queueId [" << queueId
            << "], stream parameters: " << streamParameters;

        if (callback) {
            // Note that we use 'E_SUCCESS' for the category.  Perhaps a more
            // appropriate category would be 'E_NOT_READY', and then the
            // replica queue engine could handle this case (and treat it as
            // success).

            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            status.code()     = 0;
            callback(status, streamParameters);
        }

        return;  // RETURN
    }

    // Send a configure-stream request.  Don't care about rc; 'callback' will
    // be invoked in any case -- see 'sendConfigureQueueRequest' impl.

    sendConfigureQueueRequest(streamParameters,
                              queueId,
                              uri,
                              callback,
                              false,  // is not a reconfigure-queue request
                              targetNode,
                              genCount,
                              upstreamSubQueueId);
}

void ClusterQueueHelper::closeQueueDispatched(
    const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
    unsigned int                                 upstreamSubQueueId,
    const mqbi::Cluster::HandleReleasedCallback& callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    bmqt::Uri           uri(handleParameters.uri());
    QueueContextMapIter queueContextIt = d_queues.find(uri.canonical());
    if (queueContextIt == d_queues.end()) {
        // This can occur in this scenario: self node sent a reopen-queue
        // request to upstream, which failed for some reason.  Queue was
        // eventually gc'd by the primary, and thus, self node removed queue's
        // entry from 'd_queues` data structure (with a "still non zero
        // handles associated with the queue" warning).  Eventually the
        // downstream client went down, and self node attempted to configure/
        // close/drop the queue handle, and we end up here.  See similar note
        // in 'configureQueueDispatched'.

        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Attempting to release handle for a non-existing"
            << " queue [" << handleParameters.uri()
            << "], queueId: " << handleParameters.qId()
            << ", handle parameters: " << handleParameters;

        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() =
                bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT;
            status.code() = -1;
            status.message() =
                "Attempting to release queue handle for non-existent queue.";
            callback(status);
        }

        return;  // RETURN
    }

    QueueContext*   queueContext = queueContextIt->second.get();
    QueueLiveState& qinfo        = queueContext->d_liveQInfo;

    BSLS_ASSERT_SAFE(queueContext);
    BSLS_ASSERT_SAFE(isQueueAssigned(*queueContext));

    // If reopen previously failed, should not send close queue request for it

    StreamsMap::iterator iter = qinfo.d_subQueueIds.findBySubIdSafe(
        upstreamSubQueueId);
    if (iter == qinfo.d_subQueueIds.end()) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Attempting to release handle for a non-existing"
            << " stream [" << handleParameters.uri()
            << "], subId: " << upstreamSubQueueId
            << ", handle parameters: " << handleParameters;

        if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() =
                bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT;
            status.code() = -1;
            status.message() =
                "Attempting to release queue handle for non-existent stream.";
            callback(status);
        }

        return;  // RETURN
    }

    SubQueueContext&      subQueueContext = iter->value();
    SubQueueContext::Enum state           = subQueueContext.d_state;

    if (state == SubQueueContext::k_REOPENING) {
        // Cannot send Close request until Reopen response because the
        // upstream may not be ready for it.

        // Save the request for later.
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Parking Close request until Reopen response for the stream ["
            << handleParameters.uri() << "], subId: " << upstreamSubQueueId
            << ", handle parameters: " << handleParameters;

        subQueueContext.d_pendingCloseRequests.emplace_back(handleParameters,
                                                            callback);
    }
    else {
        if (state == SubQueueContext::k_OPEN) {
            sendCloseQueueRequest(handleParameters,
                                  iter,
                                  queueContext->partitionId(),
                                  callback);
            // no need to do anything if send fails, counters are subtracted.
        }
        else if (callback) {
            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            // REVISIT: why 'E_SUCCESS' when 'hasReopenFailed'?
            status.code() = 0;
            callback(status);
        }

        if (d_cluster_p->isRaftEnabled() &&
            d_clusterState_p->isSelfPrimary(queueContext->partitionId())) {
            // The relay engine dispatched this close while self was a
            // replica.  Keep the stream.  This is to avoid erasing the
            // upstream subQueueId that a later open on self reuses
            // ('assignUpstreamSubqueueId', 'RootQueueEngine::getHandle').
            return;  // RETURN
        }

        subtractCounters(&qinfo, handleParameters, iter);
    }
}

void ClusterQueueHelper::sendCloseQueueRequest(
    const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
    StreamsMap::iterator&                        itSubStream,
    const int                                    pid,
    const mqbi::Cluster::HandleReleasedCallback& callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    mqbnet::ClusterNode* targetNode = 0;

    if (!d_cluster_p->isRemote()) {
        targetNode = d_clusterState_p->partition(pid).primaryNode();
    }
    else {
        targetNode = d_clusterData_p->electorInfo().leaderNode();
    }

    if (0 == targetNode ||
        (!d_cluster_p->isRemote() && d_clusterState_p->isSelfPrimary(pid))) {
        // Either there is no current primary/active-node or self is primary.
        // If self is primary, this routine should not have been invoked at
        // self node, but since everything is async, it's possible that self
        // node was a replica when this routine was scheduled to be invoked.
        // In any case, we simply indicate success via 'callback'.  Self node
        // will advertise correct stream parameters when an upstream node
        // eventually comes up.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": For a 'releaseHandle' request, indicating success even"
            << " though there is currently no upstream (or self is primary)."
            << " Queue [" << handleParameters << "].";

        if (callback) {
            // Note that we use 'E_SUCCESS' for the category.  Perhaps a more
            // appropriate category would be 'E_NOT_READY', and then the
            // replica queue engine could handle this case (and treat it as
            // success).

            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            status.code()     = 0;
            callback(status);
        }

        return;  // RETURN
    }

    // Substitute appropriate upstream subQueueId
    bmqp_ctrlmsg::QueueHandleParameters handleParamsCopy(handleParameters);
    if (itSubStream->subId() != bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID) {
        bmqp_ctrlmsg::SubQueueIdInfo& subQueueIdInfo =
            handleParamsCopy.subIdInfo().value();
        subQueueIdInfo.appId() = itSubStream->appId();
        subQueueIdInfo.subId() = itSubStream->subId();

        // Do not mark these subStreams until receiving response because of the
        // corner case when close queue request is received before open queue
        // response.  Instead, update count in response.
    }

    sendCloseQueueRequest(handleParamsCopy, callback, targetNode);
}

void ClusterQueueHelper::onCloseQueueResponse(
    const RequestSp&                             requestContext,
    const mqbi::Cluster::HandleReleasedCallback& callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Received closeQueue response: [request: "
                         << requestContext->request()
                         << ", response: " << requestContext->response()
                         << "]";

    // Upstream node will send a 'CloseQueueResponse' in case of success, and a
    // 'status' response in case of failure.

    if (requestContext->response().choice().isStatusValue()) {
        // Must be a failure.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Received failed closeQueue response: [request: "
            << requestContext->request()
            << ", response: " << requestContext->response()
            << "], but will treat it as success.";
    }

    if (callback) {
        // Irrespective of success or failure from upstream, we always treat
        // closeQueue response as success.  A closeQueue request can fail due
        // to various reasons like:
        // (1) Upstream node crashes w/o processing the request.
        // (2) Request times out at self node.
        // (3) Upstream rejects request (due to reasons like "Unknown QueueId",
        //     etc).
        // (4) Other reasons.

        // It is safe (and important) to treat all of the above as success so
        // that self's view of the queue and queue handle don't go out of sync.

        bmqp_ctrlmsg::Status status;
        status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
        status.code()     = 0;

        callback(status);
    }
}

void ClusterQueueHelper::onQueueHandleCreatedDispatched(mqbi::Queue*     queue,
                                                        const bmqt::Uri& uri,
                                                        bool handleCreated)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    QueueContextMapIter queueContextIt = d_queues.find(uri);
    if (queueContextIt == d_queues.end()) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Attemping to process a 'handle-created' event for queue ["
            << uri << "], queue ptr [" << queue
            << "] which does not exist in cluster state.";
        return;  // RETURN
    }

    QueueContextSp& queueContextSp = queueContextIt->second;
    BSLS_ASSERT_SAFE(queueContextSp->d_liveQInfo.d_queue_sp.get() == queue);
    BSLS_ASSERT_SAFE(
        0 < queueContextSp->d_liveQInfo.d_numHandleCreationsInProgress);
    --(queueContextSp->d_liveQInfo.d_numHandleCreationsInProgress);

    if (handleCreated) {
        // A new handle for this queue was created.  Bump up the handle count.

        ++queueContextSp->d_liveQInfo.d_numQueueHandles;
    }

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": latest num handle count for queue [" << uri
                         << "], queue ptr [" << queue << "]: "
                         << queueContextSp->d_liveQInfo.d_numQueueHandles;

    if (queueContextSp->d_liveQInfo.isIdle()) {
        // Both counters are zero.  This could occur if queue was created but
        // failed to create its first handle.

        removeQueue(queueContextIt);
    }
}

void ClusterQueueHelper::onQueueHandleDestroyedDispatched(mqbi::Queue* queue,
                                                          const bmqt::Uri& uri)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    QueueContextMapIter queueContextIt = d_queues.find(uri);
    if (queueContextIt == d_queues.end()) {
        // This could occur when replica receives a queue-unassignment advisory
        // from the primary, but has non-zero handles for the queue.  In that
        // scenario, replica will remove queue from 'd_queues' and unregister
        // the queue from the domain (but note that handles have a queueSp, so
        // the queue object will remain valid).

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Attempting to process a 'handle-destroyed' event for queue ["
            << uri << "], queue ptr [" << queue
            << "] which does not exist in cluster state.";
        return;  // RETURN
    }

    QueueContextSp& queueContextSp = queueContextIt->second;

    if (queueContextSp->d_liveQInfo.d_queue_sp.get() != queue) {
        // This means that the handle which was destroyed likely belonged to
        // the previous incarnation of the queue, and that previous incarnation
        // non longer exists in the cluster state.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Attempting to process a 'handle-destroyed' event for queue ["
            << uri << "], queue ptr [" << queue
            << "] which exists in cluster state, but with a different queue "
            << "ptr [" << queueContextSp->d_liveQInfo.d_queue_sp
            << "]. This likely means that the handle which was destroyed "
            << "belonged to a previous incarnation of the queue.";
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(
        0 <= queueContextSp->d_liveQInfo.d_numHandleCreationsInProgress);
    BSLS_ASSERT_SAFE(1 <= queueContextSp->d_liveQInfo.d_numQueueHandles);

    int numHandles = --queueContextSp->d_liveQInfo.d_numQueueHandles;

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": latest num handle count for queue [" << uri
                         << "], queue ptr [" << queue << "]: " << numHandles;

    if (0 < numHandles) {
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(0 == numHandles);

    if (!queueContextSp->d_liveQInfo.isIdle()) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description() << ": num handle count for queue ["
            << uri << "] has gone to zero but there are ["
            << queueContextSp->d_liveQInfo.d_numHandleCreationsInProgress
            << "] handle-creation events in progress and/or ["
            << queueContextSp->d_liveQInfo.d_inFlight
            << "] in flight requests.";
        return;  // RETURN
    }

    removeQueue(queueContextIt);
}

bool ClusterQueueHelper::sendConfigureQueueRequest(
    const bmqp_ctrlmsg::StreamParameters&              streamParameters,
    int                                                queueId,
    const bmqt::Uri&                                   uri,
    const mqbi::QueueHandle::HandleConfiguredCallback& callback,
    bool                                               isReconfigureRequest,
    mqbnet::ClusterNode*                               upstreamNode,
    bsls::Types::Uint64                                generationCount,
    unsigned int                                       subId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(upstreamNode);

    RequestSp request = d_cluster_p->requestManager().createRequest();

    // TODO: Replace with 'ConfigureStream' once all brokers recognize it

    const mqbcfg::AppConfig& brkrCfg = mqbcfg::BrokerConfig::get();
    if (brkrCfg.brokerVersion() == bmqp::Protocol::k_DEV_VERSION ||
        brkrCfg.configureStream()) {
        bmqp_ctrlmsg::ConfigureStream& qs =
            request->request().choice().makeConfigureStream();

        qs.qId()              = queueId;
        qs.streamParameters() = streamParameters;
    }
    else {
        bmqp_ctrlmsg::ConfigureQueueStream& qs =
            request->request().choice().makeConfigureQueueStream();
        qs.qId() = queueId;

        bmqp::ConversionUtil::convert(
            &qs.streamParameters(),
            streamParameters,
            bmqp::ConversionUtil::makeSubQueueIdInfo(streamParameters.appId(),
                                                     subId));
    }

    request->setResponseCb(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onConfigureQueueResponse,
                              this,
                              bdlf::PlaceHolders::_1,  // requestContext
                              uri,
                              streamParameters,
                              generationCount,
                              callback));

    bsls::TimeInterval timeoutMs;
    timeoutMs.setTotalMilliseconds(d_cluster_p->isStopping()
                                       ? d_clusterData_p->clusterConfig()
                                             .queueOperations()
                                             .shutdownTimeoutMs()
                                       : d_clusterData_p->clusterConfig()
                                             .queueOperations()
                                             .configureTimeoutMs());

    bmqt::GenericResult::Enum rc = d_cluster_p->sendRequest(request,
                                                            upstreamNode,
                                                            timeoutMs);

    if (rc != bmqt::GenericResult::e_SUCCESS) {
        // Note that 'on[Re]ConfigureQueueResponse' will not be invoked in this
        // case.

        // If channel is invalid, we will eventually get a new upstream node,
        // 'restoreState' logic will kick in, and correct stream parameters
        // will be advertised upstream.  So just like above, we indicate
        // success via 'callback'.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Failed to send 'configureQueue' request "
            << "(isReconfigure: " << bsl::boolalpha << isReconfigureRequest
            << "): " << request->request() << ", for queue [" << uri << "] to "
            << upstreamNode->nodeDescription() << ", rc: " << rc;
        if (callback) {
            // As above, we use 'E_SUCCESS' for the category.  Perhaps a more
            // appropriate category would be 'E_NOT_READY', and then the
            // replica queue engine could handle this case (and treat it as
            // success).

            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_NOT_CONNECTED;
            status.code()     = rc;
            status.message()  = "Failed to send";
            callback(status, streamParameters);
        }

        return false;  // RETURN
    }

    return true;
}

void ClusterQueueHelper::sendCloseQueueRequest(
    const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
    const mqbi::Cluster::HandleReleasedCallback& callback,
    mqbnet::ClusterNode*                         upstreamNode)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(upstreamNode);

    // Note that close-queue request failures are treated as success by the
    // downstream (self) node.  This is one of the reasons that this routine
    // does not return an error code.

    RequestSp request = d_cluster_p->requestManager().createRequest();
    bmqp_ctrlmsg::CloseQueue& req =
        request->request().choice().makeCloseQueue();

    req.handleParameters() = handleParameters;
    req.isFinal()          = false;

    request->setResponseCb(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onCloseQueueResponse,
                              this,
                              bdlf::PlaceHolders::_1,  // requestContext
                              callback));

    bsls::TimeInterval timeoutMs;
    timeoutMs.setTotalMilliseconds(d_cluster_p->isStopping()
                                       ? d_clusterData_p->clusterConfig()
                                             .queueOperations()
                                             .shutdownTimeoutMs()
                                       : d_clusterData_p->clusterConfig()
                                             .queueOperations()
                                             .closeTimeoutMs());

    bmqt::GenericResult::Enum rc = d_cluster_p->sendRequest(request,
                                                            upstreamNode,
                                                            timeoutMs);

    if (rc != bmqt::GenericResult::e_SUCCESS) {
        // Note that 'onCloseQueueResponse' will not be invoked in this case.

        // If channel is invalid, we will eventually get a new upstream node,
        // 'restoreState' logic will kick in, and correct stream parameters
        // will be advertised upstream.  So just like above, we indicate
        // success via 'callback'.

        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": Failed to send close-queue request: " << request->request()
            << ", for queue [" << handleParameters.uri() << "] to "
            << upstreamNode->nodeDescription() << ", rc: " << rc
            << ", but still indicating success.";

        if (callback) {
            // As above, we use 'E_SUCCESS' for the category.  Perhaps a more
            // appropriate category would be 'E_NOT_READY', and then the
            // replica queue engine could handle this case (and treat it as
            // success).

            bmqp_ctrlmsg::Status status;
            status.category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
            status.code()     = 0;
            status.message()  = "";
            callback(status);
        }
    }
}

bool ClusterQueueHelper::subtractCounters(
    QueueLiveState*                            qinfo,
    const bmqp_ctrlmsg::QueueHandleParameters& handleParameters,
    StreamsMap::iterator&                      itSubStream)
{
    BSLS_ASSERT_SAFE(qinfo);

    SubQueueContext& subQueueContext = itSubStream.value();

    bmqp::QueueUtil::subtractHandleParameters(&subQueueContext.d_parameters,
                                              handleParameters);

    // Make sure, 'd_subQueueIds' gets updated.  Consider Close queue request
    // as success always and remove subQueueId if no read/write counts are
    // left.  This is done to avoid sending reopen/deconfigure request for the
    // id.

    if (0 == subQueueContext.d_parameters.readCount() &&
        0 == subQueueContext.d_parameters.writeCount()) {
        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description() << ": Erasing subStream ["
            << itSubStream->appId() << ", " << itSubStream->subId()
            << "] on close-queue request for queue [" << handleParameters.uri()
            << "].";
        setStreamState(&subQueueContext, SubQueueContext::k_CLOSED);
        qinfo->d_subQueueIds.erase(itSubStream);

        return false;
    }
    return true;
}

void ClusterQueueHelper::restoreState(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(mqbi::Storage::k_INVALID_PARTITION_ID != partitionId);

    // This routine is invoked in the cluster node as well as cluster proxy.

    if (d_cluster_p->isRemote()) {
        restoreStateRemote();
    }
    else {
        restoreStateCluster(partitionId);
    }
}

void ClusterQueueHelper::restoreStateRemote()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_cluster_p->isRemote());

    BALL_LOG_INFO << d_cluster_p->description()
                  << ": Received state-restore event.";

    if (!d_clusterData_p->electorInfo().hasActiveLeader()) {
        BALL_LOG_INFO << d_cluster_p->description()
                      << ": Not going ahead with state restore since there is "
                      << "no active leader.";
        return;  // RETURN
    }

    // Attempt to re-issue open-queue requests for all applicable queues.
    bsls::Types::Uint64 generationCount = electorTerm();

    bsl::shared_ptr<PartitionReopenCycle> cycle =
        startPartitionReopen(0, generationCount);

    ConditionalAdvance<QueueContextMapConstIter> conditional;

    for (QueueContextMapConstIter cit = d_queues.cbegin();
         cit != d_queues.cend();
         conditional.advance(cit)) {
        const QueueContextSp& queueContext = cit->second;
        QueueLiveState&       liveQInfo    = queueContext->d_liveQInfo;

        if (!liveQInfo.d_queue_sp && liveQInfo.d_inFlight == 0) {
            // Queue instance does not exist and self node is not waiting for
            // any pending open-queue responses.  So there is no need to
            // re-issue an open-queue request for this one.

            BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                                 << ": Not performing restore of queue ["
                                 << queueContext->uri() << "].";
            continue;  // CONTINUE
        }

        if (!isQueueAssigned(*queueContext)) {
            // Queue is not assigned to a partition; get it assigned.

            if (!assignQueue(queueContext)) {
                conditional.release();
                cit = d_queues.erase(cit);
            }

            continue;  // CONTINUE
        }

        if (liveQInfo.d_queue_sp) {
            // Self node is a proxy and has created a queue instance, this
            // means the queue was successfully opened.  Need to re-issue the
            // open-queue request unconditionally because in case of proxy,
            // 'restoreState' is invoked when active node changes.
            const bmqt::GenericResult::Enum rc = restoreStateHelper(
                queueContext.get(),
                d_clusterData_p->electorInfo().leaderNode(),
                cycle);

            if (rc == bmqt::GenericResult::e_NOT_CONNECTED) {
                // Abort restore of the state: the channel is no longer valid
                // or we hit high water mark.  For the case of invalid channel,
                // we'll wait for a new one to be active and will restart
                // restoring the state from the beginning.
                return;  // RETURN
            }
            // In case of other type of failure, just continue processing other
            // queues instead of stopping the 'state restore' sequence.
        }
        // Now proceed with any pending contexts for the queue.  There could
        // be some open-queue requests from the downstream clients enqueued in
        // the proxy, but not processed because there was no active node.
        // Since there is one now, try to forward those open-queue requests to
        // the new active node.

        onQueueContextAssigned(queueContext);
    }
}

void ClusterQueueHelper::reconcileLeaderQueuesAppIds()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(d_clusterData_p->electorInfo().isSelfActiveLeader());

    // For every domain known to the cluster state, asynchronously load it (to
    // obtain its config) and then reconcile each of its assigned queues' App
    // set.  Mode-agnostic: the reconcile ultimately issues 'updateAppIds',
    // which resolves to the legacy/FSM/Raft cluster state manager.
    for (mqbc::ClusterState::DomainStatesCIter domCit =
             d_clusterState_p->domainStates().cbegin();
         domCit != d_clusterState_p->domainStates().cend();
         ++domCit) {
        if (domCit->second->queuesInfo().empty()) {
            continue;  // CONTINUE
        }

        d_clusterData_p->domainFactory()->createDomain(
            domCit->first,
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::onReconcileDomain,
                                  this,
                                  bdlf::PlaceHolders::_1,    // status
                                  bdlf::PlaceHolders::_2));  // domain
    }
}

void ClusterQueueHelper::onReconcileDomain(const bmqp_ctrlmsg::Status& status,
                                           mqbi::Domain*               domain)
{
    // executed by *ANY* thread

    if (status.category() != bmqp_ctrlmsg::StatusCategory::E_SUCCESS) {
        return;  // RETURN
    }

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::reconcileDomainQueuesAppIdsDispatched,
            this,
            domain),
        d_cluster_p);
}

void ClusterQueueHelper::reconcileDomainQueuesAppIdsDispatched(
    mqbi::Domain* domain)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(domain);

    // Leadership/availability may have changed since the (asynchronous) domain
    // load was kicked off; only the caught-up active leader may reconcile.
    if (!isSelfAvailable() ||
        !d_clusterData_p->electorInfo().isSelfActiveLeader()) {
        return;  // RETURN
    }

    mqbc::ClusterState::DomainStatesCIter domCit =
        d_clusterState_p->domainStates().find(domain->name());
    if (domCit == d_clusterState_p->domainStates().cend()) {
        return;  // RETURN
    }

    // 'updateAppIds' changes only the App content of an existing queue's
    // cluster-state entry (it never inserts/erases queues), so iterating the
    // map while issuing updates is safe.
    for (mqbc::ClusterState::UriToQueueInfoMapCIter qCit =
             domCit->second->queuesInfo().cbegin();
         qCit != domCit->second->queuesInfo().cend();
         ++qCit) {
        const mqbc::ClusterStateQueueInfo& queueInfo = *qCit->second;

        // Skip a queue not assigned or with an unassignment in flight this
        // term.
        if (queueInfo.state() !=
                mqbc::ClusterStateQueueInfo::State::k_ASSIGNED ||
            queueInfo.isUnassigning(electorTerm())) {
            continue;  // CONTINUE
        }

        bsl::vector<bsl::string> added(d_allocator_p);
        bsl::vector<bsl::string> removed(d_allocator_p);
        match(&added, &removed, queueInfo, domain->config()->mode());

        if (added.empty() && removed.empty()) {
            continue;  // CONTINUE
        }

        BALL_LOG_INFO << d_cluster_p->description()
                      << ": leader reconciling Apps for queue '"
                      << queueInfo.uri() << "' in domain '" << domain->name()
                      << "': added " << added.size() << ", removed "
                      << removed.size();

        d_clusterStateManager_p->updateAppIds(added,
                                              removed,
                                              domain->name(),
                                              queueInfo.uri().asString());
    }
}

void ClusterQueueHelper::restoreStateCluster(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(mqbi::Storage::k_INVALID_PARTITION_ID != partitionId);

    const bool allPartitions = (mqbi::Storage::k_ANY_PARTITION_ID ==
                                partitionId);

    BALL_LOG_INFO_BLOCK
    {
        BALL_LOG_OUTPUT_STREAM
            << d_cluster_p->description()
            << ": Received state-restore event for Partition [";
        if (allPartitions) {
            BALL_LOG_OUTPUT_STREAM << "ALL";
        }
        else {
            BALL_LOG_OUTPUT_STREAM << partitionId;
        }
        BALL_LOG_OUTPUT_STREAM << "].";
    }

    // A node cannot go out of AVAILABLE state other than by stopping.
    // A node should not attempt to reopen queues if it is not AVAILABLE.
    if (!isSelfAvailable()) {
        BALL_LOG_INFO << d_cluster_p->description()
                      << ": Not going ahead with restoring partition state "
                      << "because self is not AVAILABLE.  Self status: "
                      << d_clusterData_p->membership().selfNodeStatus();
        return;  // RETURN
    }

    // TODO: revisit
    if (!d_clusterData_p->electorInfo().hasActiveLeader() &&
        (allPartitions || d_cluster_p->isFSMWorkflow())) {
        // 'allPartitions' indicate this is a transition due to a leader
        // change, but we don't care if we transitioned to no active leader.
        BALL_LOG_INFO << d_cluster_p->description()
                      << ": Not going ahead with restoring partition state "
                      << "because there is no leader or leader isn't active. "
                      << "Current leader: "
                      << (d_clusterData_p->electorInfo().leaderNode()
                              ? d_clusterData_p->electorInfo()
                                    .leaderNode()
                                    ->nodeDescription()
                              : "** null **")
                      << ", leader status: "
                      << d_clusterData_p->electorInfo().leaderStatus();
        return;  // RETURN
    }

    // As the (caught-up) active leader, reconcile every assigned queue's
    // cluster-state App set against its domain config, repairing drift that no
    // live 'onDomainReconfigured' covered (an App changed while stopped, or
    // while there was no active leader).  Gated on 'allPartitions' so it runs
    // on leader/availability transitions, not on per-partition primary
    // advisories -- and once per term, since this function is also re-entered
    // whenever a *peer* becomes available, which changes neither side of the
    // comparison.  See 'd_reconciledElectorTerm'.
    if (allPartitions && d_clusterData_p->electorInfo().isSelfActiveLeader()) {
        if (d_reconciledElectorTerm != electorTerm()) {
            d_reconciledElectorTerm = electorTerm();
            reconcileLeaderQueuesAppIds();
        }
    }

    // If a specific partitionId is specified, check if partition is assigned
    // to a primary node, and if that primary is ACTIVE.
    bool                             isSelfPrimary          = false;
    const ClusterStatePartitionInfo* pinfo                  = 0;

    if (!allPartitions) {
        pinfo = &(d_clusterState_p->partition(partitionId));
        BSLS_ASSERT_SAFE(pinfo);
        if (!hasActiveAvailablePrimary(partitionId)) {
            BALL_LOG_INFO << d_cluster_p->description() << " Partition ["
                          << partitionId
                          << "]: Not restoring partition state because there "
                          << "is no ACTIVE and AVAIALBLE primary. Current "
                          << "primary: "
                          << (pinfo->primaryNode()
                                  ? pinfo->primaryNode()->nodeDescription()
                                  : "** null **")
                          << ", primary status: " << pinfo->primaryStatus();
            return;  // RETURN
        }

        // Primary for this partitionId is ACTIVE.  In Raft mode, check if
        // self is the primary.  In legacy/FSM mode, also require self to be
        // leader (leader-primary divergence is unsupported).

        if (d_cluster_p->isRaftEnabled()) {
            isSelfPrimary = pinfo->primaryNode() ==
                            d_clusterData_p->membership().selfNode();
        }
        else {
            isSelfPrimary = pinfo->primaryNode() ==
                                d_clusterData_p->membership().selfNode() &&
                            d_clusterData_p->electorInfo().isSelfLeader();
        }
    }

    /// TODO (FSM); remove after switching to FSM
    if (!d_cluster_p->isFSMWorkflow() && isSelfPrimary) {
        // Note that this fails if there are data
        mqbc::ClusterState::AssignmentVisitor doubleAssignmentVisitor =
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &mqbi::StorageProvider::unregisterQueue,
                                  d_storageManager_p,
                                  bdlf::PlaceHolders::_1,   // uri
                                  bdlf::PlaceHolders::_2);  // partitionId),

        d_clusterState_p->iterateDoubleAssignments(partitionId,
                                                   doubleAssignmentVisitor);
    }
    ConditionalAdvance<QueueContextMapConstIter> conditional;
    for (QueueContextMapConstIter cit = d_queues.cbegin();
         cit != d_queues.cend();
         conditional.advance(cit)) {
        const QueueContextSp& queueContext = cit->second;
        QueueLiveState&       liveQInfo    = queueContext->d_liveQInfo;
        if (allPartitions) {
            // Attempt to re-issue open-queue requests for all appropriate
            // queues across *all* partitions.

            if (!liveQInfo.d_queue_sp && liveQInfo.d_inFlight == 0 &&
                liveQInfo.d_pending.empty()) {
                // Queue instance does not exist, self node is not waiting for
                // any pending open-queue responses, and there are no buffered
                // open-queue contexts awaiting a primary.  So there is no need
                // to re-issue an open-queue request for this one.  (A queue
                // with pending contexts must NOT be skipped: those contexts
                // are buffered opens that only get drained by the restore
                // reaching 'onQueueContextAssigned' below.)

                // TBD: Log at INFO level for now, but eventually should be
                //      lowered to DEBUG/TRACE.

                BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                                     << " Not performing restore of queue "
                                     << "[" << queueContext->uri() << "].";
                continue;  // CONTINUE
            }

            if (!isQueueAssigned(*queueContext)) {
                // Queue is not assigned to a partition; get it assigned.

                if (!assignQueue(queueContext)) {
                    conditional.release();
                    cit = d_queues.erase(cit);
                }

                continue;  // CONTINUE
            }

            // Proceed as if a specific partitionId is specified.
            partitionId = queueContext->partitionId();
            pinfo       = &(d_clusterState_p->partition(partitionId));

            if (!hasActiveAvailablePrimary(partitionId)) {
                BMQ_LOGTHROTTLE_INFO
                    << d_cluster_p->description()
                    << " Not performing restore of queue ["
                    << queueContext->uri()
                    << "] because there is no primary or primary isn't "
                       "ACTIVE. Current primary: "
                    << (pinfo->primaryNode()
                            ? pinfo->primaryNode()->nodeDescription()
                            : "** null **")
                    << ", primary status: " << pinfo->primaryStatus();
                continue;  // CONTINUE
            }
            if (d_cluster_p->isRaftEnabled()) {
                isSelfPrimary = pinfo->primaryNode() ==
                                d_clusterData_p->membership().selfNode();
            }
            else {
                isSelfPrimary = pinfo->primaryNode() ==
                                    d_clusterData_p->membership().selfNode() &&
                                d_clusterData_p->electorInfo().isSelfLeader();
            }
        }
        else if (queueContext->partitionId() != partitionId) {
            // Skip the queue as its assigned to a different partitionId.
            continue;  // CONTINUE;
        }

        // Attempt to re-issue open-queue requests for all appropriate queues
        // assigned to that partition.

        BSLS_ASSERT_SAFE(isQueueAssigned(*queueContext));
        BSLS_ASSERT_SAFE(isQueuePrimaryAvailable(*queueContext));

        // Before 'restoreStateHelper', so that the reopen does not carry the
        // handle parameters of a stale parked open.
        restartStaleStoragePending(queueContext.get());

        // Start restore cycle
        bsl::shared_ptr<PartitionReopenCycle> cycle =
            startPartitionReopen(partitionId, pinfo->primaryLeaseId());

        // Verify the CSL if needed by comparing it with the Domain config
        if (liveQInfo.d_queue_sp) {
            if (isSelfPrimary) {
                bsl::vector<bsl::string> added(d_allocator_p);
                bsl::vector<bsl::string> removed(d_allocator_p);
                mqbi::Domain* domain = liveQInfo.d_queue_sp->domain();

                match(&added,
                      &removed,
                      *queueContext->d_stateQInfo_sp,
                      domain->config()->mode());

                if (!removed.empty() || !added.empty()) {
                    VoidFunctor park = bdlf::BindUtil::bindS(
                        d_allocator_p,
                        &ClusterQueueHelper::convertToLocal,
                        this,
                        queueContext,
                        domain);

                    // Apps drifted from the domain config.  Defer the
                    // conversion until the CSL is reconciled and
                    // 'onQueueUpdated' resumes it.  The primary never proposes
                    // the update itself; reconciliation is leader-driven
                    // ('onDomainReconfigured' for a live change,
                    // 'reconcileLeaderQueuesAppIds' on becoming active
                    // leader).
                    liveQInfo.d_pendingUpdates.push_back(park);

                    continue;  // CONTINUE
                }
                else {
                    convertToLocal(queueContext, domain);
                }
            }
            else {
                // A queue self was the primary for is already remote by now:
                // 'PartitionRaft' converted it when it stepped down, and its
                // id was allocated when it was opened, so there is nothing to
                // fix up before reopening it upstream.
                if (queueContext->d_liveQInfo.d_numQueueHandles != 0) {
                    const bmqt::GenericResult::Enum rc = restoreStateHelper(
                        queueContext.get(),
                        pinfo->primaryNode(),
                        cycle);

                    if (rc == bmqt::GenericResult::e_NOT_CONNECTED) {
                        // Abort restore of the state: the channel is no
                        // longer valid or we hit high water mark.  For the
                        // case of invalid channel, we'll wait for a new
                        // one to be active and will restart restoring the
                        // state from the beginning.
                        return;  // RETURN
                    }
                    // In case of other type of failure, just continue
                    // processing other queues instead of stopping the
                    // 'state restore' sequence.

                    // REVISIT: this code sends pending Open Queue requests
                    // without waiting for the Reopen Queue Response.
                }
                else {
                    // In the case of a cluster member, queues are deleted
                    // 'lazily' when receiving a notification from the
                    // primary.  This replica may have fully closed the
                    // queue, but the queue has not been deleted by the
                    // primary if another replica still uses it; however
                    // from this replica's perspective, we don't want to
                    // reopen the queue.  Transition state back to k_OPEN
                    // so that any pending open requests can proceed.
                    BMQ_LOGTHROTTLE_INFO
                        << d_cluster_p->description()
                        << ": Skipping restore of " << queueContext->uri()
                        << " because it has no active queue handles";

                    setStreamState(queueContext, SubQueueContext::k_OPEN);
                }

                // We also need to issue requests for any pending contexts:
                // when a primary fails over, the queue may have been
                // already open on this node, and all clients which were
                // connected to the old primary will immediately reconnect,
                // some might connect to this node and will issue an open
                // queue.  Because primary just got lost, those open queue
                // requests were not processed, but appended to the pending
                // context list, so once we have an active primary, we
                // should process them.
            }
            // else, Queue instance is not created, but the queue is assigned.
            // Proceed ahead.
        }

        // In all cases, _attempt_ to process pending open queue requests
        replayStoragePending(queueContext.get());
        onQueueContextAssigned(queueContext);
    }
}

bmqt::GenericResult::Enum ClusterQueueHelper::restoreStateHelper(
    QueueContext*                                queueContext,
    mqbnet::ClusterNode*                         activeNode,
    const bsl::shared_ptr<PartitionReopenCycle>& cycle)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(queueContext);
    BSLS_ASSERT_SAFE(activeNode);

    QueueLiveState&           queueInfo = queueContext->d_liveQInfo;
    bmqt::GenericResult::Enum rc        = bmqt::GenericResult::e_SUCCESS;
    const mqbi::Queue*        queuePtr  = queueInfo.d_queue_sp.get();

    BSLS_ASSERT_SAFE(queuePtr);

    const bsls::Types::Uint64 generationCount = cycle->generationCount();

    for (StreamsMap::iterator iter = queueInfo.d_subQueueIds.begin();
         iter != queueInfo.d_subQueueIds.end();
         ++iter) {
        SubQueueContext& subQueueContext = iter->value();

        const bmqp_ctrlmsg::QueueHandleParameters& parameters =
            subQueueContext.d_parameters;

        if (bmqp::QueueUtil::isEmpty(parameters)) {
            BMQ_LOGTHROTTLE_INFO
                << "#INVALID_REOPENQUEUE_REQ " << d_cluster_p->description()
                << ": Not sending ReopenQueue request to "
                << activeNode->nodeDescription()
                << "[parameters: " << parameters
                << ", reason: 'All read,write,admin counts are <= 0]";

            setStreamState(&subQueueContext, SubQueueContext::k_OPEN);
            continue;  // CONTINUE
        }
        const SubQueueContext::Enum state = subQueueContext.d_state;
        if (subQueueContext.d_generationCount == generationCount) {
            if (state == SubQueueContext::k_REOPENING ||
                state == SubQueueContext::k_OPEN ||
                state == SubQueueContext::k_FAILED) {
                BMQ_LOGTHROTTLE_INFO
                    << d_cluster_p->description()
                    << ": Not sending ReopenQueue request to "
                    << activeNode->nodeDescription()
                    << "[parameters: " << parameters << ", state: " << state
                    << ", reason: the generationCount is the same]";
                continue;  // CONTINUE
            }
        }
        // else will send new request and drop the pending response

        setStreamState(&subQueueContext, SubQueueContext::k_CLOSED);

        // All pending Open requests must be cancelled by 'cancelAllRequests'
        // upon node state change or Stop request or active node down.
        /// Including ReOpen requests.
        BSLS_ASSERT_SAFE(subQueueContext.d_numOpenRequestsInFlight == 0);

        rc = sendReopenQueueRequest(queueContext,
                                    &subQueueContext,
                                    activeNode,
                                    cycle,
                                    1);
    }

    return rc;
}

void ClusterQueueHelper::deleteQueue(QueueContext* queueContext)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(queueContext);
    BSLS_ASSERT_SAFE(queueContext->d_liveQInfo.d_queue_sp);

    mqbi::Queue* queue = queueContext->d_liveQInfo.d_queue_sp.get();

    queue->domain()->unregisterQueue(queue);
    queueContext->d_liveQInfo.d_queue_sp.reset();
}

void ClusterQueueHelper::removeQueue(const QueueContextMapIter& it)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_queues.end() != it);

    QueueContextSp& queueContextSp = it->second;

    BSLS_ASSERT_SAFE(
        0 == queueContextSp->d_liveQInfo.d_numHandleCreationsInProgress);
    BSLS_ASSERT_SAFE(0 == queueContextSp->d_liveQInfo.d_numQueueHandles);
    BSLS_ASSERT_SAFE(0 ==
                     queueContextSp->d_liveQInfo.d_queueExpirationTimestampMs);

    mqbc::ClusterState::DomainState& domState =
        d_clusterState_p->getDomainState(
            queueContextSp->d_liveQInfo.d_queue_sp->domain()->name());
    domState.adjustOpenedQueueCount(-1);

    if (!d_cluster_p->isStopping()) {
        if (!queueContextSp->d_liveQInfo.d_pending.empty() ||
            (0 < queueContextSp->d_liveQInfo.d_inFlight)) {
            // If self is not stopping, and there are pending or in-flight
            // requests, don't remove the queue.
            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description()
                << ": num handle count for queue [" << it->first
                << "] has gone to zero but there are ["
                << queueContextSp->d_liveQInfo.d_pending.size()
                << "] pending contexts and ["
                << queueContextSp->d_liveQInfo.d_inFlight
                << "] in-flight contexts for the queue.";
            return;  // RETURN
        }
    }
    const int pid = queueContextSp->partitionId();

    if (d_cluster_p->isRemote()) {
        // All criteria for removing queue from the proxy has been met (no
        // handles, and no pending or in-flight contexts).
        unsigned int qId = queueContextSp->d_liveQInfo.d_id;
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": Removing queue '" << queueContextSp->uri()
                             << "' with queueId " << qId << " from Partition ["
                             << pid << "].";

        d_queuesById.erase(qId);

        // Delete the queue instance.
        deleteQueue(queueContextSp.get());

        // Delete the queue entry from cluster state.
        d_queues.erase(it);

        return;  // RETURN
    }

    if (d_cluster_p->isStopping()) {
        // Need to delete the queue instance if self is stopping, to enforce
        // proper destruction of objects at shutdown.  Nothing else needs to be
        // done, even if self is primary.

        deleteQueue(queueContextSp.get());

        return;  // RETURN
    }

    if (!d_clusterState_p->isSelfPrimary(pid)) {
        // Replica node.  Queue instance is deleted only upon receiving queue
        // unassignment advisory from the primary.  Nothing else to do here.

        return;  // RETURN
    }

    // Self is a primary, it may or may not be active.  The case where it is
    // active is an obvious one.  It can be passive in this scenario: self is
    // chosen as the primary for a partition, but before it could transition to
    // active primary, it receives close-queue request(s) for the remote queue,
    // and since primary (self) is not ready, it will treat them as success,
    // which may lead to queue handles being deleted, and this routine being
    // invoked.  So we cannot assert that self is *active* primary here.

    // Queue's storage may or may not be empty.  It will be checked in
    // 'gcExpiredQueues' routine, and queue will be marked for gc, and
    // eventually gc'd if it matches the criteria.
}

void ClusterQueueHelper::removeQueueRaw(const QueueContextMapIter& it)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const QueueContextSp& queueContextSp = it->second;

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description() << ": Removing queue '"
                         << queueContextSp->uri() << "' with queueId "
                         << queueContextSp->d_liveQInfo.d_id
                         << " from Partition ["
                         << queueContextSp->partitionId() << "].";

    mqbi::Queue* queue = queueContextSp->d_liveQInfo.d_queue_sp.get();
    if (queue) {
        d_clusterState_p->updatePartitionNumActiveQueues(
            queueContextSp->partitionId(),
            -1);
        deleteQueue(queueContextSp.get());
    }

    d_queuesById.erase(queueContextSp->d_liveQInfo.d_id);
    d_queues.erase(it);
}

void ClusterQueueHelper::onSelfNodeStatus(
    bmqp_ctrlmsg::NodeStatus::Value value)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // This routine is invoked only in the cluster nodes.

    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());

    BALL_LOG_INFO << d_cluster_p->description()
                  << " onSelfNodeStatus: self node status: " << value;

    restoreState(mqbi::Storage::k_ANY_PARTITION_ID);
}

void ClusterQueueHelper::onClusterLeader(
    mqbnet::ClusterNode*                node,
    mqbc::ElectorInfoLeaderStatus::Enum status)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (status == mqbc::ElectorInfoLeaderStatus::e_PASSIVE) {
        return;  // RETURN
    }

    // This routine is invoked in the cluster node as well as cluster proxy.

    BALL_LOG_INFO << d_cluster_p->description()
                  << " onClusterLeader: new leader: "
                  << (node ? node->nodeDescription() : "** none **")
                  << ", leader status: " << status;

    if (status == mqbc::ElectorInfoLeaderStatus::e_ACTIVE) {
        restoreState(mqbi::Storage::k_ANY_PARTITION_ID);
    }

    if (d_cluster_p->isRemote()) {
        // non-proxy (replica) case is handled by
        // afterPartitionPrimaryAssignment

        if (node == 0) {
            onUpstreamNodeChange(0, mqbi::Storage::k_ANY_PARTITION_ID);
        }
        else if (status == mqbc::ElectorInfoLeaderStatus::e_ACTIVE) {
            onUpstreamNodeChange(node, mqbi::Storage::k_ANY_PARTITION_ID);
        }
    }
}

void ClusterQueueHelper::onQueueAssigned(
    const bsl::shared_ptr<mqbc::ClusterStateQueueInfo>& info)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(info);

    const mqbnet::ClusterNode* leaderNode =
        d_clusterData_p->electorInfo().leaderNode();
    const bsl::string& leaderDescription = leaderNode
                                               ? leaderNode->nodeDescription()
                                               : "** UNKNOWN**";

    QueueContextSp      queueContext;
    QueueContextMapIter queueContextIt = d_queues.find(info->uri());

    if (queueContextIt != d_queues.end()) {
        // We already have a queueContext created for that queue
        queueContext = queueContextIt->second;
        // 'ClusterState::assignQueue' set 'info' to 'k_ASSIGNED' before this
        // observer fires; 'd_stateQInfo_sp', which 'isQueueAssigned' reads, is
        // set below.
        BSLS_ASSERT_SAFE(info->state() ==
                         mqbc::ClusterStateQueueInfo::State::k_ASSIGNED);

        if (queueContext->d_stateQInfo_sp) {
            // Queue context is aware of assigned queue, so there must not be
            // partitionId/queueKey mismatch.  And d_queueKeys must also
            // contain the key.
            BSLS_ASSERT_SAFE(
                (queueContext->partitionId() == info->partitionId()) &&
                (queueContext->key() == info->key()));
            BSLS_ASSERT_SAFE(1 ==
                             d_clusterState_p->queueKeys().count(info->key()));

            BSLS_ASSERT_SAFE(!info->isUnassigning(electorTerm()));

            onQueueContextAssigned(queueContext);
            return;  // RETURN
        }
        else {
            // Update queue's mapping etc.
            BSLA_MAYBE_UNUSED mqbc::ClusterState::QueueKeysInsertRc insertRc =
                d_clusterState_p->queueKeys().insert(info->key());
            BSLS_ASSERT_SAFE(insertRc.second);
        }
    }
    else {
        // First time hearing about this queue.  Update 'queueKeys' and
        // ensure that queue key is unique.
        BSLA_MAYBE_UNUSED mqbc::ClusterState::QueueKeysInsertRc insertRc =
            d_clusterState_p->queueKeys().insert(info->key());
        BSLS_ASSERT_SAFE(insertRc.second);

        // Create the queueContext.
        queueContext = bsl::allocate_shared<QueueContext>(d_allocator_p,
                                                          info->uri());

        d_queues[info->uri()] = queueContext;
    }
    mqbc::ClusterState::DomainState& domainState =
        *d_clusterState_p->domainStates().at(info->uri().qualifiedDomain());

    domainState.adjustQueueCount(1);

    queueContext->d_stateQInfo_sp = info;
    // Queue assignment from the leader is honored per the info updated
    // above

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Assigned queue: " << *info;

    if (d_cluster_p->isRaftEnabled() &&
        d_clusterData_p->electorInfo().isSelfActiveLeader() &&
        isSelfAvailable() && domainState.domain()) {
        // Correct queues which assignments were pending at the time of domain
        // update proposal
        mqbi::Domain*            domain = domainState.domain();
        bsl::vector<bsl::string> added(d_allocator_p);
        bsl::vector<bsl::string> removed(d_allocator_p);
        match(&added, &removed, *info, domain->config()->mode());

        if (!added.empty() || !removed.empty()) {
            d_clusterStateManager_p->updateAppIds(added,
                                                  removed,
                                                  domain->name(),
                                                  info->uri().asString());
        }
    }

    // NOTE: Even if it is not needed to invoke 'onQueueContextAssigned' in the
    //       case we just created it (because there are no pending
    //       contexts), we still call it regardless for the logging.
    onQueueContextAssigned(queueContext);
}

void ClusterQueueHelper::onQueueUnassigned(
    const bsl::shared_ptr<mqbc::ClusterStateQueueInfo>& info)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(info);

    const bsl::string& leaderDesc =
        d_clusterData_p->electorInfo().leaderNode()->nodeDescription();

    const QueueContextMapIter queueContextIt = d_queues.find(info->uri());
    if (queueContextIt == d_queues.end()) {
        // We don't know about that uri .. nothing to do, but error because
        // it should not happen.
        //
        // NOTE: it may happen if the node is starting, hasn't yet
        //       synchronized its cluster state but receives an
        //       unassignment advisory from the leader.
        BMQ_LOGTHROTTLE_ERROR << d_cluster_p->description()
                              << ": Ignoring queue unassignment from leader "
                              << leaderDesc
                              << ", for unknown queue: " << *info;

        BSLS_ASSERT_SAFE(0 ==
                         d_clusterState_p->queueKeys().count(info->key()));
        // Since queue uri is unknown to self node, queue key should be
        // unknown too.

        return;  // RETURN
    }

    const QueueContextSp& queueContextSp = queueContextIt->second;
    QueueLiveState&       qinfo          = queueContextSp->d_liveQInfo;

    if (!queueContextSp->d_stateQInfo_sp) {
        // Queue is known but not assigned.  Error because it should not occur.
        // Note that it may occur if self node is starting, received an
        // open-queue request for this queue (and thus, populated 'd_queues'
        // with this queue entry), and then received this advisory, without
        // ever hearing about this queue from the leader.

        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": Ignoring queue unassignment from leader " << leaderDesc
            << ", for queue: " << *info
            << " because self node sees queue as unassigned.";
        return;  // RETURN
    }
    BSLS_ASSERT_SAFE(queueContextSp->partitionId() == info->partitionId() &&
                     queueContextSp->key() == info->key());

    if (0 != qinfo.d_numQueueHandles) {
        // This could occur if destruction of a handle at self node is delayed
        // (note that we enqueue handleSp to various threads when it is removed
        // from a queue) until after a queue unassignment advisory is received.

        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << ": Received queue unassignment from leader "
                             << leaderDesc << ", for queue: " << *info
                             << " but num handle count is ["
                             << qinfo.d_numQueueHandles << "].";
    }

    // Read before 'removeQueueRaw' below can erase the entry.
    const bool hasParkedOpens = !qinfo.d_pending.empty();

    if (qinfo.d_inFlight != 0 || !qinfo.d_pending.empty()) {
        // If we have in flight requests, we can't delete the QueueInfo
        // references; so we simply reset it's members.  This can occur in
        // this scenario:
        // 1) Self node (replica) receives a close-queue request and
        //    forwards it to primary.
        // 2) Primary receives close-queue request and decides to unmap the
        //    queue and broadcast queue-unassignment advisory.
        // 3) Before self can receive queue-unassignment advisory from the
        //    primary, it receives an open-queue request for the same
        //    queue.
        // 4) Self bumps up queue's in-flight/pending count, and sends
        //    request to the primary.
        // 5) Self receives queue-unassignment advisory from the primary.

        // The pending/inFlight request received in (4) will eventually get
        // processed, or rejected (the old primary will reject it) and
        // reprocessed from the beginning with the assignment step.

        BMQ_LOGTHROTTLE_INFO
            << d_cluster_p->description()
            << ": While processing queue assignment from leader " << leaderDesc
            << ", for queue: " << *info
            << ", resetting queue info: [in-flight contexts: "
            << qinfo.d_inFlight
            << ", pending contexts: " << qinfo.d_pending.size() << "]";

        if (queueContextSp->d_liveQInfo.d_queue_sp) {
            d_clusterState_p->updatePartitionNumActiveQueues(
                info->partitionId(),
                -1);
        }
        d_queuesById.erase(qinfo.d_id);
        setStreamState(queueContextSp, SubQueueContext::k_CLOSED);
        qinfo.resetButKeepPending();
        // CQH will recreate 'queueContextSp->d_liveQInfo.d_queue_sp' upon
        // 'onOpenQueueResponse'

        queueContextSp->d_stateQInfo_sp.reset();
    }
    else {
        // Nothing is pending, it is safe to delete all references.
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": All references to queue: " << *info
                             << " removed.";

        removeQueueRaw(queueContextIt);
    }
    if (d_clusterState_p->isSelfPrimary(info->partitionId())) {
        // Unregister the queue/storage from the partition, which will end
        // up issuing a QueueDeletion record.  Note that this method is
        // async.
        d_storageManager_p->unregisterQueue(info->uri(), info->partitionId());
    }
    // Replicas create/update/delete storage upon Replication events
    // (queueCreationCb/queueDeletionCb)

    d_clusterState_p->queueKeys().erase(info->key());
    d_clusterState_p->domainStates()
        .at(info->uri().qualifiedDomain())
        ->adjustQueueCount(-1);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Unassigned queue: " << *info;

    if (hasParkedOpens && d_cluster_p->isRaftEnabled()) {
        // The parked opens need the queue assigned again.  This is to avoid
        // leaving them parked when the leader answered an earlier assignment
        // request as already done, before proposing this unassignment.
        const QueueContextMapIter it = d_queues.find(info->uri());
        if (it != d_queues.end() && !assignQueue(it->second)) {
            d_queues.erase(it);
        }
    }
}

void ClusterQueueHelper::onQueueUpdated(
    const bmqt::Uri&        uri,
    BSLA_MAYBE_UNUSED const bsl::string& domain,
    const AppInfos&                      addedAppIds,
    const AppInfos&                      removedAppIds)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());

    if (!uri.isValid()) {
        // This is an appID update for the entire domain, instead of any
        // individual queue. Nothing to do for the queue helper.

        return;  // RETURN
    }
    BSLS_ASSERT_SAFE(uri.qualifiedDomain() == domain);

    QueueContextMapIter qiter = d_queues.find(uri);
    BSLS_ASSERT_SAFE(qiter != d_queues.end());

    QueueContext& queueContext = *qiter->second;
    mqbi::Queue*  queue        = queueContext.d_liveQInfo.d_queue_sp.get();
    const int     partitionId  = queueContext.partitionId();
    BSLS_ASSERT_SAFE(partitionId != mqbi::Storage::k_INVALID_PARTITION_ID);

    if (queue) {
        // This node is either replica or primary.
        // Currently, 'RelayQueueEngine' does not do anything in
        // 'afterAppIdRegisteredDispatched' / 'afterAppIdRegisteredDispatched'.
        // Replicas create/update/delete storage upon Replication events
        // (queueCreationCb/queueDeletionCb).
        //
        // 'RootQueueEngine' calls 'storageManager()->updateQueuePrimary'
        // which calls 'fs->writeQueueCreationRecord' and
        // 'addVirtualStoragesInternal' / 'removeVirtualStorageInternal'.

        // TODO: replace with one call
        d_cluster_p->dispatcher()->execute(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  afterAppIdRegisteredDispatched,
                                  queue,
                                  addedAppIds),
            queue);

        d_cluster_p->dispatcher()->execute(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  afterAppIdUnregisteredDispatched,
                                  queue,
                                  removedAppIds),
            queue);
    }
    // else, if there is no queue, then either 'createQueueFactory' (when the
    // queue gets created) or 'convertToLocal' (when the node becomes primary)
    // calls 'storageSp->addVirtualStorage' and 'fs->writeQueueCreationRecord'.

    // REVISIT: The above does not seems to check the state of primary, if any.
    // If the queue is updated, then:
    //  1) there is a leader (the source of the update).
    //  2) the queue must be assigned.
    // If the queue is assigned, there was a primary, so QueueCreationRecord is
    // not a concern.
    // If the queue exists, the queue has either 'RootQueueEngine' or
    // 'RelayQueueEngine'.  The former takes care of AppCreationRecords.
    // If there is no queue, this code does not write AppCreationRecords.  This
    // will be done by 'StorageManager::registerQueue' at the time of the queue
    // creation on primary.

    bmqu::Printer<AppInfos> printer1(&addedAppIds);
    bmqu::Printer<AppInfos> printer2(&removedAppIds);
    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Updated queue: " << uri
                         << ", addedAppIds: " << printer1
                         << ", removedAppIds: " << printer2;

    if (!queueContext.d_liveQInfo.d_pendingUpdates.empty()) {
        // Swap the contexts to process them one by one and also clear the
        // pendingContexts of the queue info: they will be enqueued back, if
        // needed.
        bsl::vector<VoidFunctor> pending(d_allocator_p);
        pending.swap(queueContext.d_liveQInfo.d_pendingUpdates);

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description() << ": processing "
                             << pending.size() << " pending Apps Updates.";

        for (bsl::vector<VoidFunctor>::iterator it = pending.begin();
             it != pending.end();
             ++it) {
            (*it)();
        }
    }

    // Resume open queue request(s) waiting for new App(s) _after_
    // 'convertToLocal'
    processPendingContexts(qiter->second.get());
}

void ClusterQueueHelper::onUpstreamNodeChange(mqbnet::ClusterNode* node,
                                              int                  partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    for (QueueContextMapConstIter cit = d_queues.begin();
         cit != d_queues.end();
         ++cit) {
        const QueueContextSp& queueContextSp = cit->second;
        mqbi::Queue* queue = queueContextSp->d_liveQInfo.d_queue_sp.get();

        if (!queue) {
            continue;  // CONTINUE
        }

        if (partitionId != mqbi::Storage::k_ANY_PARTITION_ID &&
            partitionId != queueContextSp->partitionId()) {
            continue;  // CONTINUE
        }

        if (node == 0) {
            setStreamState(queueContextSp, SubQueueContext::k_CLOSED);
            // Replica makes all open queues buffer PUTs.
            queue->dispatcher()->execute(
                bdlf::BindUtil::bindS(d_allocator_p,
                                      &mqbi::Queue::onLostUpstream,
                                      queue),
                queue);
        }
    }
}

void ClusterQueueHelper::dropPeerHandles(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // A peer opened these because self was its primary for 'partitionId'.  It
    // is not anymore, so the peer reopens against the new primary and what it
    // relayed here and was not acked for is its own to re-send -- the same
    // position 'ClusterOrchestrator::dropPeerQueues' leaves a peer in when it
    // goes down, from the other direction.
    //
    // Erase the entry before releasing the handle: until the erase, a message
    // still in flight from that peer finds it and would reach a handle that
    // is being torn down.  'drop(false)' skips the deconfigure, so the
    // release runs within the dispatched call rather than after a round trip
    // upstream, and it runs while the queue is still a local one, so it takes
    // the root path and sends no close to a new primary that never knew the
    // handle.
    size_t numDropped = 0;

    for (ClusterNodeSessionMapIter nit =
             d_clusterData_p->membership().clusterNodeSessionMap().begin();
         nit != d_clusterData_p->membership().clusterNodeSessionMap().end();
         ++nit) {
        mqbc::ClusterNodeSession* ns    = nit->second.get();
        CNSQueueHandleMap&        qhMap = ns->queueHandles();

        CNSQueueHandleMapIter qit = qhMap.begin();
        while (qit != qhMap.end()) {
            mqbi::QueueHandle* qh = qit->second.d_handle_p;
            BSLS_ASSERT_SAFE(qh);

            if (qh->queue()->partitionId() != partitionId) {
                ++qit;
                continue;  // CONTINUE
            }

            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description() << ": " << ns->description()
                << ": dropping the handle it opened on ["
                << qh->queue()->uri().asString() << "], self no longer the "
                << "primary of Partition [" << partitionId << "].";

            qhMap.erase(qit++);

            qh->clearClient(false);
            qh->drop(false);  // no deconfigure: there is no upstream to tell
            ++numDropped;
        }
    }

    if (0 != numDropped) {
        BALL_LOG_INFO << d_cluster_p->description() << ": dropped "
                      << numDropped << " peer handle(s) of Partition ["
                      << partitionId << "].";
    }
}

void ClusterQueueHelper::cancelOpenRequests(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_cluster_p->isRaftEnabled());

    // 'onOpenQueueResponse' retries 'e_CANCELED' / 'e_NOT_PRIMARY'.
    bmqp_ctrlmsg::ControlMessage response;
    bmqp_ctrlmsg::Status&        failure = response.choice().makeStatus();
    failure.category() = bmqp_ctrlmsg::StatusCategory::E_CANCELED;
    failure.code()     = mqbi::ClusterErrorCode::e_NOT_PRIMARY;
    failure.message()  = "Primary changed";

    d_cluster_p->requestManager().cancelComponentRequests(
        response,
        bmqp::RequestManagerComponentId::partitionRaft(partitionId));
}

void ClusterQueueHelper::setStreamState(SubQueueContext*      subQueueContext,
                                        SubQueueContext::Enum state)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(subQueueContext);

    d_clusterData_p->scheduler().cancelEventAndWait(
        &subQueueContext->d_reopenRetryHandle);

    subQueueContext->d_state = state;
}

void ClusterQueueHelper::setStreamState(const QueueContextSp& queueContextSp,
                                        SubQueueContext::Enum state)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queueContextSp);

    QueueLiveState& queueInfo = queueContextSp->d_liveQInfo;

    for (StreamsMap::iterator iter = queueInfo.d_subQueueIds.begin();
         iter != queueInfo.d_subQueueIds.end();
         ++iter) {
        setStreamState(&iter->value(), state);
    }
}

// CREATORS
ClusterQueueHelper::ClusterQueueHelper(
    mqbc::ClusterData*         clusterData,
    mqbc::ClusterState*        clusterState,
    mqbi::ClusterStateUpdater* clusterStateManager,
    bslma::Allocator*          allocator)
: d_allocator_p(allocator)
, d_nextQueueId(0)
, d_reconciledElectorTerm(0)
, d_clusterData_p(clusterData)
, d_clusterState_p(clusterState)
, d_cluster_p(&clusterData->cluster())
, d_clusterStateManager_p(clusterStateManager)
, d_storageManager_p(0)
, d_queues(allocator)
, d_queuesById(allocator)
, d_reopenCycles(allocator)
, d_stopContexts(allocator)
, d_isShutdownLogicOn(false)
{
    BSLS_ASSERT(
        d_clusterData_p->clusterConfig()
            .queueOperations()
            .configureTimeoutMs() <=
        d_clusterData_p->clusterConfig().queueOperations().closeTimeoutMs());
    // The timeout for configureQueue should be less than or equal to the
    // timeout of closeQueue to prevent out-of-order processing of
    // closeQueue (e.g. closeQueue sent after configureQueue but timeout
    // response processed first for the closeQueue)
}

ClusterQueueHelper::~ClusterQueueHelper()
{
    // NOTHING: Interface
}

void ClusterQueueHelper::initialize()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    d_clusterData_p->membership().registerObserver(this);
    d_clusterData_p->electorInfo().registerObserver(this);
    d_clusterState_p->registerObserver(this);
}

void ClusterQueueHelper::teardown()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    d_clusterState_p->unregisterObserver(this);
    d_clusterData_p->electorInfo().unregisterObserver(this);
    d_clusterData_p->membership().unregisterObserver(this);
}

void ClusterQueueHelper::openQueue(
    const bmqt::Uri&                                          uri,
    mqbi::Domain*                                             domain,
    const bmqp_ctrlmsg::QueueHandleParameters&                handleParameters,
    const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>& clientContext,
    const mqbi::Cluster::OpenQueueCallback&                   callback)
{
    // ===                                                                  ===
    // TBD: This should not take the domain, but look it up itself !          =
    // ===                                                                  ===
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(handleParameters.qId() !=
                     bmqp::QueueId::k_UNASSIGNED_QUEUE_ID);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Initiating openQueue of '" << uri << "' for '"
                         << clientContext->description() << "'";

#define CALLBACK_FAILURE(REASON, CODE)                                        \
    do {                                                                      \
        BMQ_LOGTHROTTLE_ERROR                                                 \
            << d_cluster_p->description()                                     \
            << ": Received an openQueue request from a cluster peer "         \
            << "node for '" << uri << "' that I can not process "             \
            << "[reason: '" << (REASON) << "']";                              \
        bmqp_ctrlmsg::Status failure;                                         \
        failure.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;         \
        failure.code()     = CODE;                                            \
        failure.message()  = REASON;                                          \
        mqbi::OpenQueueConfirmationCookieSp temp;                             \
        callback(failure, 0, bmqp_ctrlmsg::OpenQueueResponse(), temp);        \
    } while (0)

    if (d_cluster_p->isStopping()) {
        bsl::string                  reason = k_SELF_NODE_IS_STOPPING;
        mqbi::ClusterErrorCode::Enum errorCode =
            mqbi::ClusterErrorCode::e_STOPPING;
        CALLBACK_FAILURE(reason, errorCode);
        return;  // RETURN
    }

    bmqt::Uri uriKey;
    createQueueUriKey(&uriKey, uri, d_allocator_p);
    // Get the 'uri' that should be used as 'canonical' representation of
    // that queue on that host.

    QueueContextMapIter queueContextIt = d_queues.find(uriKey);

    // NOTE: See TBD in 'onGetDomainDispatched': if the request comes from a
    //       peer inside the cluster, 'clientIdentity' will represent our own
    //       identity instead of that of the peer; which is obviously wrong;
    //       however, here we only want to use it to determine whether the
    //       request comes from a peer node in the cluster (and not a client or
    //       a proxy broker), and so this is still fine.
    if (isClusterPeer(*clientContext)) {
        // The request came from a peer in the cluster, make sure we are the
        // primary for the partition.  Since we received the openQueue request
        // from a in-cluster peer node, we should have already received a queue
        // advisory assignment from the leader about that queue; however maybe
        // events will come out of order, so just return a NOT_PRIMARY
        // retryable error in this case and let the peer re-emit a request.
        bsl::string                  reason;
        mqbi::ClusterErrorCode::Enum errorCode =
            mqbi::ClusterErrorCode::e_UNKNOWN;
        if (queueContextIt == d_queues.end()) {
            reason    = "Not aware of that queue";
            errorCode = mqbi::ClusterErrorCode::e_UNKNOWN_QUEUE;
            CALLBACK_FAILURE(reason, errorCode);
            return;  // RETURN
        }
        const int pid = queueContextIt->second->partitionId();
        if (!isSelfAvailablePrimary(pid)) {
            bmqu::MemOutStream errorDesc;
            errorDesc << "Not the primary for Partition [" << pid << "]";
            reason    = errorDesc.str();
            errorCode = mqbi::ClusterErrorCode::e_NOT_PRIMARY;
            CALLBACK_FAILURE(reason, errorCode);
            return;  // RETURN
        }
    }

    // Create an OpenQueue context for that request.
    OpenQueueContextSp context(new (*d_allocator_p)
                                   OpenQueueContext(domain,
                                                    handleParameters,
                                                    clientContext,
                                                    callback),
                               d_allocator_p);

    // 'OpenQueueContext::~OpenQueueContext' decrements 'd_inFlight' counter.

    bool isAssigned = false;

    // Check if we are already aware of the queue.
    if (queueContextIt != d_queues.end()) {
        // Already aware of the queue; but the queue may not yet have been
        // assigned.
        QueueContext& queueContext = *queueContextIt->second;

        context->setQueueContext(&queueContext);

        // In case queue was marked for expiration, explicitly unmark it.  Note
        // that self may be a replica or a passive primary, but it's ok to
        // simply unmark the queue.  Also note that this is the necessary and
        // sufficient place to unmark a queue, as 'openQueue' is the entry
        // point.
        queueContext.d_liveQInfo.d_queueExpirationTimestampMs = 0;

        if (isQueuePrimaryAvailable(queueContext)) {
            // Queue is already assigned and the primary is AVAILABLE, all
            // good; move on to next step, i.e., processing the open request.
            processOpenQueueRequest(context);
            isAssigned = true;
        }
        else {
            // The queue is already known but either not assigned, or its
            // primary is not yet available.  In both scenarios, we append that
            // context to the pending list that will be picked up and resumed
            // once the next event (primary available, queue assigned) happens.

            queueContext.d_liveQInfo.d_pending.push_back(context);

            BALL_LOGTHROTTLE_INFO_BLOCK(k_MAX_INSTANT_MESSAGES,
                                        k_NS_PER_MESSAGE)
            {
                BALL_LOG_OUTPUT_STREAM << d_cluster_p->description()
                                       << ": Appending openQueue request for '"
                                       << uri << "' from '"
                                       << clientContext->description()
                                       << "' to pending contexts [";
                if (d_cluster_p->isRemote()) {
                    BALL_LOG_OUTPUT_STREAM
                        << "queueId: "
                        << bmqp::QueueId::QueueIdInt(
                               queueContext.d_liveQInfo.d_id)
                        << ", leaderNode: "
                        << (d_clusterData_p->electorInfo().leaderNode()
                                ? d_clusterData_p->electorInfo()
                                      .leaderNode()
                                      ->nodeDescription()
                                : "** none **");
                }
                else {
                    const int pid = queueContext.partitionId();
                    if (pid == mqbi::Storage::k_INVALID_PARTITION_ID) {
                        BALL_LOG_OUTPUT_STREAM << "partitionId: invalid";
                    }
                    else {
                        const ClusterStatePartitionInfo& partition =
                            d_clusterState_p->partition(pid);
                        BALL_LOG_OUTPUT_STREAM
                            << "Partition: " << pid << ", partitionPrimary: "
                            << (partition.primaryNode()
                                    ? partition.primaryNode()
                                          ->nodeDescription()
                                    : "** none **")
                            << ", primaryStatus: "
                            << partition.primaryStatus();
                    }
                }
                BALL_LOG_OUTPUT_STREAM << "]";
            }

            // There *might* be a scenario where there is an active leader, but
            // the queue is still unassigned (depending upon the order in which
            // a new/failover open-queue request and queue-unassignment
            // advisory are received).  So to be safe, we explicitly attempt to
            // assign the queue, which is a no-op in case there is no leader.

            isAssigned = isQueueAssigned(queueContext);

            // In CSL, unassignment is async.
            // Since QueueUnassignmentAdvisory can contain multiple queues,
            // canceling pending Advisory is not an option.
            // Instead, initiate new QueueAssignemntAdvisory which must
            // take effect after old QueueUnassignemntAdvisory.
        }
    }
    else {
        // Unaware of the queue; create the queueContext struct and initiate
        // the assignment procedure.
        QueueContextSp queueContext;
        queueContext.createInplace(d_allocator_p, uriKey, d_allocator_p);

        context->setQueueContext(queueContext.get());

        // Register the context to the pending list.
        queueContext->d_liveQInfo.d_pending.push_back(context);

        // Need to insert before calling 'assignQueue'
        queueContextIt = d_queues.emplace(uriKey, queueContext).first;
    }

    // A queue with a pending unassignment request is assigned but parked.  Ask
    // for an assignment anyway: the leader orders it after the unassignment,
    // so the queue comes back and the parked contexts drain.
    if (!isAssigned ||
        hasPendingUnassignmentRequest(*queueContextIt->second)) {
        // Initiate the assignment.
        if (!assignQueue(queueContextIt->second)) {
            d_queues.erase(queueContextIt);
        }
    }
}

void ClusterQueueHelper::configureQueue(
    mqbi::Queue*                                       queue,
    const bmqp_ctrlmsg::StreamParameters&              streamParameters,
    unsigned int                                       upstreamSubQueueId,
    const mqbi::QueueHandle::HandleConfiguredCallback& callback)
{
    // executed by the associated *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());
    BSLS_ASSERT_SAFE(queue->uri().isCanonical());

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::configureQueueDispatched,
                              this,
                              queue->uri(),
                              queue->id(),         // Use upstream queueId
                              upstreamSubQueueId,  // Use upstream subQueueId
                              streamParameters,
                              callback),
        d_cluster_p);
}

void ClusterQueueHelper::closeQueue(
    mqbi::Queue*                                 queue,
    const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
    unsigned int                                 upstreamSubQueueId,
    const mqbi::Cluster::HandleReleasedCallback& callback)
{
    // executed by the associated *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    // TBD: Populate the 'bmqp_ctrlmsg::SubQueueIdInfo' of the handleParameters
    //      with subStream-specific (appId, upstreamSubQueueId) if applicable.
    //      Note that handleParameters passed here are from the 'QueueContext'
    //      and thus should not be relied upon to retrieve the appId.  Hence,
    //      this method may additionally require a 'appId' argument.

    bmqp_ctrlmsg::QueueHandleParameters handleParams = handleParameters;
    handleParams.qId()                               = queue->id();

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::closeQueueDispatched,
                              this,
                              handleParams,
                              upstreamSubQueueId,
                              callback),
        d_cluster_p);
}

void ClusterQueueHelper::onConversionToRemote(
    mqbi::Queue*                               queue,
    const bmqp_ctrlmsg::QueueHandleParameters& handleParameters)
{
    // executed by the associated *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onConversionToRemoteDispatched,
            this,
            queue,
            handleParameters),
        d_cluster_p);
}

void ClusterQueueHelper::onConversionToRemoteDispatched(
    mqbi::Queue*                               queue,
    const bmqp_ctrlmsg::QueueHandleParameters& handleParameters)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqt::Uri     uri(handleParameters.uri());
    QueueContextMapIter queueContextIt = d_queues.find(uri.canonical());

    if (queueContextIt == d_queues.end()) {
        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << ": conversion to remote of queue [" << uri
                             << "] which does not exist in cluster state.";
        return;  // RETURN
    }

    QueueLiveState& qinfo = queueContextIt->second->d_liveQInfo;

    if (qinfo.d_queue_sp.get() != queue) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": conversion to remote of queue [" << uri << "], queue ptr ["
            << queue << "] which exists in cluster state, but with a "
            << "different queue ptr [" << qinfo.d_queue_sp << "].";
        return;  // RETURN
    }

    StreamsMap::iterator subStreamIt = qinfo.d_subQueueIds.findByAppIdSafe(
        bmqp::QueueUtil::extractAppId(handleParameters));

    if (subStreamIt == qinfo.d_subQueueIds.end()) {
        BMQ_LOGTHROTTLE_ERROR
            << d_cluster_p->description()
            << ": conversion to remote of a non-existing stream [" << uri
            << "], handle parameters: " << handleParameters;
        return;  // RETURN
    }

    // Overwrite the flags and counts: as the primary, self had no upstream, so
    // this view is either zero or, if the queue was remote before, whatever it
    // held then, which the local opens and closes since have not tracked.  The
    // handles are the truth.  Keep the uri and 'subIdInfo'.  This is to avoid
    // the Reopen request advertising the downstream subId of the first handle
    // of this appId ('QueueState::add') in place of the upstream subQueueId.
    bmqp_ctrlmsg::QueueHandleParameters& parameters =
        subStreamIt->value().d_parameters;
    parameters.flags()      = handleParameters.flags();
    parameters.readCount()  = handleParameters.readCount();
    parameters.writeCount() = handleParameters.writeCount();
    parameters.adminCount() = handleParameters.adminCount();

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": upstream view of stream ["
                         << subStreamIt->appId() << ", "
                         << subStreamIt->subId() << "] of queue [" << uri
                         << "] set to " << handleParameters
                         << " on conversion to remote.";

    // The conversion runs on the partition's thread and the new primary can
    // become active before it reports, in which case the restore that ran
    // then found this stream empty and declined to reopen it.  Now that its
    // counts are known, run it again; it is a no-op until the partition has
    // an active primary, and one for any stream already reopened under the
    // current generation.
    restoreState(queueContextIt->second->partitionId());
}

void ClusterQueueHelper::onQueueHandleCreated(mqbi::Queue*     queue,
                                              const bmqt::Uri& uri,
                                              bool             handleCreated)
{
    // executed by the associated *QUEUE DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(queue->inDispatcherThread());
    BSLS_ASSERT_SAFE(uri.isCanonical());

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onQueueHandleCreatedDispatched,
            this,
            queue,
            uri,
            handleCreated),
        d_cluster_p);
}

void ClusterQueueHelper::onQueueHandleDestroyed(mqbi::Queue*     queue,
                                                const bmqt::Uri& uri)
{
    // executed by *ANY* thread
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(uri.isCanonical());

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onQueueHandleDestroyedDispatched,
            this,
            queue,
            uri),
        d_cluster_p);
}

void ClusterQueueHelper::processPeerOpenQueueRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbc::ClusterNodeSession*           requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(request.choice().isOpenQueueValue());
    BSLS_ASSERT_SAFE(request.choice().openQueue().handleParameters().qId() !=
                     bmqp::QueueId::k_UNASSIGNED_QUEUE_ID);

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Received openQueueRequest from '"
                         << requester->description() << "': " << request;

    // Unlike in 'mqba::ClientSession::processOpenQueue()', this request is
    // only invoked when receiving a request from a peer node in the cluster,
    // so we 1) trust the source and don't need to validate the URI, 2) don't
    // have to qualify the domain.

    // Also note that this is the *only* entry point for an open-queue request
    // received from a peer in the cluster.

    if (d_cluster_p->isStopping()) {
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                          mqbi::ClusterErrorCode::e_STOPPING,
                          k_SELF_NODE_IS_STOPPING);

        return;  // RETURN
    }

    const bmqp_ctrlmsg::OpenQueue& req = request.choice().openQueue();
    const bmqp_ctrlmsg::QueueHandleParameters& handleParams =
        req.handleParameters();

    if (bmqp::QueueUtil::isEmpty(handleParams)) {
        // This code path is not expected to bit hit, so protect against it,
        // and alarm for investigation.
        BMQTSK_ALARMLOG_ALARM("INVALID_OPENQUEUE_REQ")
            << d_cluster_p->description()
            << ": Rejecting invalid openQueueRequest from '"
            << requester->description() << "': " << request
            << BMQTSK_ALARMLOG_END;

        sendErrorResponse(
            requester->clusterNode(),
            request,
            bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
            0,
            "At least one of [read|write|admin]Count must be > 0");

        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(d_clusterData_p->domainFactory());
    d_clusterData_p->domainFactory()->createDomain(
        bmqt::Uri(handleParams.uri()).qualifiedDomain(),
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::onGetDomain,
            this,
            bdlf::PlaceHolders::_1,  // status
            bdlf::PlaceHolders::_2,  // domain
            request,
            requester,
            requester->handleRequesterContext()->requesterId()));
}

void ClusterQueueHelper::processPeerConfigureStreamRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbc::ClusterNodeSession*           requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (d_cluster_p->isStopping()) {
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                          mqbi::ClusterErrorCode::e_STOPPING,
                          k_SELF_NODE_IS_STOPPING);

        return;  // RETURN
    }

    bmqp_ctrlmsg::ConfigureStream  adaptor;
    bmqp_ctrlmsg::ConfigureStream& req = adaptor;

    if (request.choice().isConfigureQueueStreamValue()) {
        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": Received configureQueueStreamRequest from ["
                             << requester->description() << "]: " << request;

        bmqp::ConversionUtil::convert(&adaptor,
                                      request.choice().configureQueueStream());
    }
    else {
        BSLS_ASSERT_SAFE(request.choice().isConfigureStreamValue());

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": Received configureStreamRequest from ["
                             << requester->description() << "]: " << request;

        req = request.choice().configureStream();
    }

    // Lookup the handle.
    CNSQueueHandleMapCIter it = requester->queueHandles().find(req.qId());
    if (it == requester->queueHandles().end()) {
        // Failure.

        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Received configureQueueStream request from ["
            << requester->description() << "] for a queue with unknown Id "
            << "(" << req.qId() << ").";

        // Send error response.
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                          -1,
                          "Unknown queueId");

        return;  // RETURN
    }

    const CNSQueueState& queueContext = it->second;
    if (queueContext.d_isFinalCloseQueueReceived) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << "Received unexpected configureQueue request from '"
            << requester->description() << "' for queue with Id (" << req.qId()
            << "), for which final closeQueue request was already "
            << "received.";

        // Send error response

        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                          -1,
                          "Unexpected configureQueue request");

        return;  // RETURN
    }

    mqbi::QueueHandle* handle = queueContext.d_handle_p;

    // Validate subQueueId (if specified)
    CNSStreamsMap::const_iterator sqiIter =
        it->second.d_subQueueInfosMap.findByAppIdSafe(
            req.streamParameters().appId());
    if (sqiIter == it->second.d_subQueueInfosMap.end()) {
        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << "Received configureQueueStream request from ["
                             << requester->description()
                             << "] for a queue with id (" << req.qId()
                             << ") and unknown appId ("
                             << req.streamParameters().appId() << ").";

        // Send error response.
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                          -1,
                          "Unknown queueId");

        return;  // RETURN
    }

    // Configure the queue handle.

    handle->configure(
        req.streamParameters(),
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onHandleConfigured,
                              this,
                              bdlf::PlaceHolders::_1,  // status
                              bdlf::PlaceHolders::_2,  // config
                              request,
                              requester));
}

void ClusterQueueHelper::processPeerCloseQueueRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbc::ClusterNodeSession*           requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(request.choice().isCloseQueueValue());

    BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                         << ": Received closeQueueRequest from '"
                         << requester->description() << "': " << request;

    const bmqp_ctrlmsg::CloseQueue& req = request.choice().closeQueue();
    const bmqp::QueueId             queueId =
        bmqp::QueueUtil::createQueueIdFromHandleParameters(
            req.handleParameters());
    // Lookup the handle
    CNSQueueHandleMapIter it = requester->queueHandles().find(queueId.id());
    if (it == requester->queueHandles().end()) {
        // Failure ...
        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << ": Received closeQueue request from '"
                             << requester->description()
                             << "' for a queue with unknown id (" << queueId
                             << ")";

        // Send error response
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                          -1,
                          "Unknown queueId");

        return;  // RETURN
    }

    CNSQueueState& queueContext = it->second;
    if (queueContext.d_isFinalCloseQueueReceived) {
        BMQ_LOGTHROTTLE_WARN
            << d_cluster_p->description()
            << ": Received closeQueue request from '"
            << requester->description() << "' for queue with Id (" << queueId
            << "), for which final closeQueue request was already "
            << "received.";

        // Send error response
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                          -1,
                          "Duplicate closeQueue request");

        return;  // RETURN
    }

    mqbi::QueueHandle* handle = queueContext.d_handle_p;

    // Validate subQueueId (if specified)
    const unsigned int subId = bmqp::QueueUtil::extractSubQueueId(
        req.handleParameters());
    CNSStreamsMap::const_iterator sqiIter =
        it->second.d_subQueueInfosMap.findBySubIdSafe(subId);
    if (sqiIter == it->second.d_subQueueInfosMap.end()) {
        BMQ_LOGTHROTTLE_WARN << d_cluster_p->description()
                             << ": Received closeQueue request from ["
                             << requester->description()
                             << "] for a queue with unknown subQueueId ("
                             << queueId << ").";

        // Send error response.
        sendErrorResponse(requester->clusterNode(),
                          request,
                          bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                          -1,
                          "Unknown subQueueId");

        return;  // RETURN
    }

    queueContext.d_isFinalCloseQueueReceived = req.isFinal();

    // Release the queueHandle
    handle->release(
        req.handleParameters(),
        req.isFinal(),
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::onHandleReleased,
                              this,
                              bdlf::PlaceHolders::_1,  // handle
                              bdlf::PlaceHolders::_2,  // result
                              request,
                              requester));
}

void ClusterQueueHelper::processShutdownEvent()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Need to delete and unregister all queues which have no handles from the
    // domain.  Such queues will eventually be gc'd but that may take a while,
    // something that we don't want when shutting down.
    // This works for both cluster members and proxies: 'deleteQueue' skips
    // storage reset when 'isRemote()' and 'unregisterQueue' is proxy-safe.

    bmqp_ctrlmsg::Status cancelStatus;
    cancelStatus.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
    cancelStatus.code()     = mqbi::ClusterErrorCode::e_STOPPING;
    cancelStatus.message()  = "Node is stopping";

    for (QueueContextMapIter it = d_queues.begin(); it != d_queues.end();
         ++it) {
        QueueContextSp& queueContextSp = it->second;
        QueueLiveState& qinfo          = queueContextSp->d_liveQInfo;
        mqbi::Queue*    queue          = qinfo.d_queue_sp.get();

        if (!queue) {
            continue;  // CONTINUE
        }

        finishAllOpening(queueContextSp, cancelStatus);

        if (!qinfo.isIdle()) {
            // Queue has non-zero handles.  Since self is stopping, self will
            // receive/send close-queue requests for this queue, and eventually
            // num handles will go to zero, and queue will be removed.

            continue;  // CONTINUE
        }

        // Queue has no handles.

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": Deleting queue instance [" << queue->uri()
                             << "], queueKey [" << queueContextSp->key()
                             << "] which was assigned to Partition ["
                             << queueContextSp->partitionId()
                             << "], because self is going down.";

        deleteQueue(queueContextSp.get());
    }
}

void ClusterQueueHelper::requestToStopQueues()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Assume Shutdown V2
    d_isShutdownLogicOn = true;

    // Prevent future queue operations from sending PUSHes and GC.
    for (QueueContextMapIter it = d_queues.begin(); it != d_queues.end();
         ++it) {
        QueueContextSp& queueContextSp = it->second;
        QueueLiveState& qinfo          = queueContextSp->d_liveQInfo;
        mqbi::Queue*    queue          = qinfo.d_queue_sp.get();

        if (!queue) {
            continue;  // CONTINUE
        }

        queue->dispatcher()->execute(
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &mqbi::Queue::setStopping,
                                  queue),
            queue);
    }
}

void ClusterQueueHelper::contextHolder(
    BSLA_MAYBE_UNUSED const bsl::shared_ptr<StopContext>& contextSp,
    const VoidFunctor&                                    action)
{
    if (action) {
        action();
    }
}

void ClusterQueueHelper::sendErrorResponse(
    mqbnet::ClusterNode*                destination,
    const bmqp_ctrlmsg::ControlMessage& request,
    bmqp_ctrlmsg::StatusCategory::Value category,
    int                                 code,
    const char*                         message)
{
    bdlma::LocalSequentialAllocator<1024> localAllocator(d_allocator_p);
    bmqp_ctrlmsg::ControlMessage          response(&localAllocator);

    response.rId()               = request.rId();
    bmqp_ctrlmsg::Status& status = response.choice().makeStatus();

    status.category() = category;
    status.code()     = code;
    status.message()  = message;

    d_clusterData_p->messageTransmitter().sendMessage(response, destination);
}

bsl::shared_ptr<ClusterQueueHelper::StopContext>
ClusterQueueHelper::processNodeStoppingNotification(
    mqbnet::ClusterNode*                clusterNode,
    const bmqp_ctrlmsg::ControlMessage* request,
    mqbc::ClusterNodeSession*           ns,
    const VoidFunctor&                  callback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(clusterNode);

    // The 'shared_ptr' serves as a reference count of all pending queue
    // operations.  Once all functors complete, the 'finishStopSequence'
    // deleter sends back StopResponse.

    // No need to wait for CONFIRMs, the waiting is done by the shutting down
    // node.

    bsl::shared_ptr<StopContext> contextSp(
        new (*d_allocator_p) StopContext(clusterNode, callback, d_allocator_p),
        bdlf::BindUtil::bindS(d_allocator_p,
                              &ClusterQueueHelper::finishStopSequence,
                              this,
                              bdlf::PlaceHolders::_1),  // context
        d_allocator_p);

    if (request) {
        // Take the name of the cluster from the request, not the local
        // 'd_cluster_p->name()'.  The latter may refer to the virtual cluster
        // as it is exposed to this node, but the stop request may contain the
        // name of the original cluster.
        contextSp->d_response.choice()
            .makeClusterMessage()
            .choice()
            .makeStopResponse()
            .clusterName() = request->choice()
                                 .clusterMessage()
                                 .choice()
                                 .stopRequest()
                                 .clusterName();
        contextSp->d_response.rId() = request->rId();
    }

    // If this node is already processing StopRequest from the same
    // 'clusterNode', do not start another processing.

    if (setStopContext(clusterNode, contextSp)) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": starting processing StopRequest/advisory from "
                      << clusterNode->nodeDescription();

        // StopRequests have replaced E_STOPPING advisory.
        // In any case, do minimal (V2) work unless explicitly requested

        // StopRequest processing.
        // This node can be an Upstream or a Downstream (or both, when we
        // support multiple Primaries) for (some) queues.
        // As an Upstream, this node can have open handles (opened by the
        // shutting down node being a Downstream) and needs to de-configure
        // them.
        // As a Downstream, this node can have open queues belonging to
        // 'ns->primaryPartitions()' or (as a Proxy) just have the shutting
        // down node as the active node
        // ('d_clusterData_p->electorInfo().leaderNode() == clusterNode').
        // This node needs to make all such open queues buffer PUTs by
        // calling 'onOpenUpstream' with '0' as 'genCount'.

        // 1) from Replica ('ns') to Primary, by Cluster.
        //    The Upstream (Primary) deconfigures all open handles.
        //
        // 2) from Primary ('ns') to Replica: by Cluster
        //    Replica does not have open handles.
        //    Replica makes all open queues buffer PUTs.
        //
        // 3) from Proxy to Replica: by ClientSession (not here)
        //    The Replica deconfigures all open handles.
        //
        // 4) from Replica ('ns') to Proxy: by ClusterProxy
        //    Proxy does not have open handles, nothing to do.
        //    Proxy makes all open queues buffer PUTs.
        //
        // 5) from Replica to Replica: not supported

        // The buffering of PUTs must happen before deconfiguring,
        // otherwise Primary can receive broadcast PUTs without consumers.
        // For this reason, shutting down broker sends StopRequest to
        // cluster nodes only after all StopResponses from all Proxies (if
        // any).

        if (ns) {
            // As an Upstream, deconfigure queues of the (shutting down)
            // ClusterNodeSession 'ns'.
            // Call 'mqbi::QueueHandle::deconfigureAll' for each handle

            const mqbc::ClusterNodeSession::QueueHandleMap& handles =
                ns->queueHandles();

            for (mqbc::ClusterNodeSession::QueueHandleMap::const_iterator cit =
                     handles.begin();
                 cit != handles.end();
                 ++cit) {
                cit->second.d_handle_p->deconfigureAll(
                    bdlf::BindUtil::bindS(d_allocator_p,
                                          &ClusterQueueHelper::contextHolder,
                                          this,
                                          contextSp,
                                          VoidFunctor()));
            }
            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << ": deconfiguring " << handles.size()
                          << " handles while processing StopRequest from "
                          << clusterNode->nodeDescription() << " "
                          << contextSp.numReferences();
        }

        // Downstreams do not deconfigure queues in V2.
        // See comment in 'ClusterProxy::processPeerStopRequest'

        // As a Downstream, notify relevant queues about their shutting
        // down upstream
        for (QueueContextMapConstIter cit = d_queues.begin();
             cit != d_queues.end();
             ++cit) {
            const QueueContextSp& queueContextSp = cit->second;
            const QueueLiveState& queueLiveState = queueContextSp->d_liveQInfo;
            mqbi::Queue*          queue = queueLiveState.d_queue_sp.get();

            if (0 == queue || bmqp::QueueId::k_UNASSIGNED_QUEUE_ID ==
                                  queueContextSp->d_liveQInfo.d_id) {
                continue;  // CONTINUE
            }

            if (!d_cluster_p->isRemote()) {
                const int pid = queueContextSp->partitionId();
                const ClusterStatePartitionInfo& pinfo =
                    d_clusterState_p->partition(pid);

                // Ask the cluster state, not
                // 'ClusterNodeSession::primaryPartitions': Raft never
                // populates that vector, since its only writer is
                // 'ClusterUtil::onPartitionPrimaryAssignment', reached from
                // the ClusterStateManagers that Raft mode does not create.
                if (pinfo.primaryNode() != clusterNode) {
                    continue;  // CONTINUE
                }

                if (bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE !=
                    pinfo.primaryStatus()) {
                    // It's possible for a primary node to be non-active
                    // when it is shutting down -- if it was stopped before
                    // the node had a chance to transition to active
                    // primary for this partition.

                    continue;  // CONTINUE
                }
            }
            else if (d_clusterData_p->electorInfo().leaderNode() !=
                     clusterNode) {
                continue;  // CONTINUE
            }

            if (queueLiveState.d_subQueueIds.findBySubIdSafe(
                    bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID) ==
                queueLiveState.d_subQueueIds.end()) {
                // Only buffering PUTs.  Still sending CONFIRMs
                continue;  // CONTINUE
            }

            VoidFunctor inner = bdlf::BindUtil::bindS(
                d_allocator_p,
                &mqbi::Queue::onOpenUpstream,
                queue,
                0,
                bmqp::QueueId::k_DEFAULT_SUBQUEUE_ID,
                true);

            VoidFunctor outer = bdlf::BindUtil::bindS(
                d_allocator_p,
                &ClusterQueueHelper::contextHolder,
                this,
                contextSp,
                inner);

            queue->dispatcher()->execute(
                outer,
                queue,
                mqbi::DispatcherEventType::e_DISPATCHER);

            // Use 'mqbi::DispatcherEventType::e_DISPATCHER' to avoid
            // (re)enabling 'd_flushList'
        }
    }
    else {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": chaining processing StopRequest/advisory from "
                      << clusterNode->nodeDescription()
                      << " to the previous one";
    }

    return contextSp;
}

void ClusterQueueHelper::onLeaderAvailable()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // This routine is invoked only in the cluster nodes.

    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());

    BALL_LOG_INFO << d_cluster_p->description()
                  << ": On leader available, restoring state.";

    restoreState(mqbi::Storage::k_ANY_PARTITION_ID);
}

void ClusterQueueHelper::onNodeAvailable()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(d_cluster_p->isRaftEnabled());

    // In Raft a partition primary is reported E_ACTIVE for its partition as
    // soon as it wins leadership, but its *node* only reaches E_AVAILABLE once
    // all of its partitions have leaders; 'hasActiveAvailablePrimary' gates on
    // both.  Open-queue requests that arrive in that window are buffered in
    // 'd_pending' awaiting the primary node's availability.  Re-drive state
    // restore on any peer becoming available so those pending contexts get
    // processed.  Idempotent: restore dedups via reopen cycles / in-flight
    // tracking, so re-running it for an unrelated peer is a harmless no-op.
    BALL_LOG_INFO << d_cluster_p->description()
                  << ": On node available, restoring state.";

    restoreState(mqbi::Storage::k_ANY_PARTITION_ID);
}

bool ClusterQueueHelper::setStopContext(
    const mqbnet::ClusterNode*          clusterNode,
    const bsl::shared_ptr<StopContext>& contextSp)
{
    bsl::weak_ptr<StopContext>&  currentWp = d_stopContexts[clusterNode];
    bsl::shared_ptr<StopContext> currentSp = currentWp.lock();
    bool                         result    = true;

    if (currentSp) {
        // There is another StopContext for the same `clusterNode`.
        BSLS_ASSERT_SAFE(!currentSp->d_previous_sp);
        currentSp->d_previous_sp = contextSp;

        result = false;
    }
    d_stopContexts[clusterNode] = contextSp;

    return result;
}

void ClusterQueueHelper::finishStopSequence(StopContext* context)
{
    // executed by *ANY* thread
    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::finishStopSequenceDispatched,
            this,
            context),
        d_cluster_p);
}

void ClusterQueueHelper::finishStopSequenceDispatched(StopContext* context)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (!context->d_response.choice().isUndefinedValue()) {
        d_clusterData_p->messageTransmitter().sendMessage(context->d_response,
                                                          context->d_peer);
    }
    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": finishing processing StopRequest/advisory from "
                  << context->d_peer->nodeDescription();

    if (context->d_callback) {
        context->d_callback();
    }

    d_allocator_p->deleteObject(context);
}

void ClusterQueueHelper::checkUnconfirmedV2(
    const bsls::TimeInterval&    whenToStop,
    const bsl::function<void()>& completionCallback)
{
    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::checkUnconfirmedV2Dispatched,
            this,
            whenToStop,
            completionCallback),
        d_cluster_p);
}

void ClusterQueueHelper::checkUnconfirmedV2Dispatched(
    const bsls::TimeInterval&    whenToStop,
    const bsl::function<void()>& completionCallback)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    bsls::Types::Int64 result = 0;
    for (QueueContextMapIter it = d_queues.begin(); it != d_queues.end();
         ++it) {
        QueueContextSp& queueContextSp = it->second;
        QueueLiveState& qinfo          = queueContextSp->d_liveQInfo;
        mqbi::Queue*    queue          = qinfo.d_queue_sp.get();

        if (!queue) {
            continue;  // CONTINUE
        }

        queue->dispatcher()->execute(bdlf::BindUtil::bindS(d_allocator_p,
                                                           &countUnconfirmed,
                                                           &result,
                                                           queue),
                                     queue);
        queue->dispatcher()->synchronize(queue);
    }

    // Synchronize with all Queue Dispatcher threads
    bslmt::Latch latch(1);
    d_cluster_p->dispatcher()->executeOnAllQueues(
        mqbi::Dispatcher::VoidFunction(),  // empty
        mqbi::DispatcherClientType::e_QUEUE,
        bdlf::BindUtil::bindS(d_allocator_p, &bslmt::Latch::arrive, &latch));

    latch.wait();

    if (result == 0) {
        BALL_LOG_INFO << d_cluster_p->description()
                      << ": no unconfirmed message(s)";

        completionCallback();
        return;
    }

    bsls::TimeInterval t = bsls::SystemTime::now(
        bsls::SystemClockType::e_MONOTONIC);

    if (t < whenToStop) {
        BALL_LOG_INFO << d_cluster_p->description() << ": waiting for "
                      << result << " unconfirmed message(s)";

        t.addSeconds(1);
        if (t > whenToStop) {
            t = whenToStop;
        }
        bdlmt::EventScheduler::EventHandle eventHandle;
        // Never cancel the timer
        d_clusterData_p->scheduler().scheduleEvent(
            &eventHandle,
            t,
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &ClusterQueueHelper::checkUnconfirmedV2,
                                  this,
                                  whenToStop,
                                  completionCallback));

        return;  // RETURN
    }
    else {
        BALL_LOG_WARN << d_cluster_p->description() << ": giving up on "
                      << result << " unconfirmed message(s)";
        completionCallback();
    }
}

int ClusterQueueHelper::gcExpiredQueues(bool               immediate,
                                        const bsl::string& domainName)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    enum RcEnum {
        rc_SUCCESS             = 0,
        rc_CLUSTER_IS_STOPPING = -1,
        rc_SELF_IS_NOT_PRIMARY = -2,
        rc_SELF_IS_NOT_LEADER  = -3,
    };

    if (d_cluster_p->isStopping()) {
        return rc_CLUSTER_IS_STOPPING;  // RETURN
    }

    if (!d_clusterState_p->isSelfActivePrimary()) {
        // Fast path -- self is not active primary for *any* partition.
        return rc_SELF_IS_NOT_PRIMARY;  // RETURN
    }

    bsls::Types::Int64 currentTimestampMs = bmqu::Time::highResolutionTimer() /
                                            bdlt::TimeUnitRatio::k_NS_PER_MS;

    bdlma::LocalSequentialAllocator<512> vecAlloc(d_allocator_p);
    bsl::vector<QueueContextMapIter>     queuesToGc(&vecAlloc);

    for (QueueContextMapIter it = d_queues.begin(); it != d_queues.end();
         ++it) {
        QueueContextSp& queueContextSp = it->second;
        QueueLiveState& qinfo          = queueContextSp->d_liveQInfo;
        const int       pid            = queueContextSp->partitionId();

        if (domainName != "" &&
            it->second->uri().qualifiedDomain().compare(domainName) != 0) {
            continue;  // CONTINUE
        }

        // Only an assigned queue can be gc'd.  A 'k_NONE' placeholder (an
        // assignment not yet committed) has a null cache.  An unassignment
        // marker from an earlier term did not commit, so it is ignored below
        // by the current-term comparison and the queue is gc'd afresh.
        if (!queueContextSp->d_stateQInfo_sp) {
            continue;  // CONTINUE
        }

        if (!d_clusterState_p->isSelfActivePrimary(pid)) {
            continue;  // CONTINUE
        }

        if (queueContextSp->d_stateQInfo_sp->isUnassigning(electorTerm()) &&
            d_clusterData_p->electorInfo().isSelfLeader()) {
            // Self wrote the advisory and it is from this term, so it may
            // still commit.
            continue;  // CONTINUE
        }

        if (hasPendingUnassignmentRequest(*queueContextSp)) {
            // Send the request again: it may not have reached the leader,
            // and only the leader can tell.  The tests below are skipped
            // deliberately -- an open arriving meanwhile is parked, not
            // served, and is satisfied by the assignment that follows the
            // unassignment, so waiting for 'd_pending' to drain would wait
            // forever.  Nothing can open the queue while it awaits
            // unassignment, so it is as idle as when GC first selected it.
            BSLS_ASSERT_SAFE(0 == qinfo.d_numHandleCreationsInProgress);
            BSLS_ASSERT_SAFE(0 == qinfo.d_numQueueHandles);
            BSLS_ASSERT_SAFE(0 == qinfo.d_inFlight);
            BSLS_ASSERT_SAFE(0 == qinfo.d_queue_sp ||
                             qinfo.d_queue_sp->storage()->isEmpty());

            queuesToGc.push_back(it);
            continue;  // CONTINUE
        }

        // With asynchronous CSL repair, it is possible to have
        // '0 == qinfo.d_queue_sp' while waiting for QueueUpdate

        if (qinfo.d_numHandleCreationsInProgress) {
            continue;  // CONTINUE
        }
        if (qinfo.d_numQueueHandles) {
            continue;  // CONTINUE
        }
        if (!queueContextSp->d_liveQInfo.d_pending.empty()) {
            continue;  // CONTINUE
        }
        if (queueContextSp->d_liveQInfo.d_inFlight) {
            continue;  // CONTINUE
        }

        if (0 == qinfo.d_queue_sp) {
            // Even though queue is assigned to an active primary node (self),
            // it is possible that queue instance does not exist.  This could
            // occur if this queue was recovered at startup and there have been
            // no clients for this queue.

            if (immediate) {
                // Skip a queue with outstanding messages.  This is to avoid
                // unassigning a queue whose journal deletion the primary then
                // refuses (the storage stays under the old queueKey).
                if (d_storageManager_p->isStorageEmpty(it->first, pid)) {
                    queuesToGc.push_back(it);
                }
                continue;  // CONTINUE
            }

            if (0 == qinfo.d_queueExpirationTimestampMs) {
                // Queue's expiration time hasn't been set yet.  Check if queue
                // has any outstanding messages.  We need to query this through
                // the StorageMgr.

                if (d_storageManager_p->isStorageEmpty(it->first, pid)) {
                    // Queue has no outstanding messages.  It can be updated
                    // with an expiration timestamp.

                    qinfo.d_queueExpirationTimestampMs =
                        currentTimestampMs + d_clusterData_p->clusterConfig()
                                                 .queueOperations()
                                                 .keepaliveDurationMs();
                }

                continue;  // CONTINUE
            }

            if (currentTimestampMs < qinfo.d_queueExpirationTimestampMs) {
                continue;  // CONTINUE
            }

            // Queue can be gc'd.

            queuesToGc.push_back(it);
            continue;  // CONTINUE
        }

        // Queue instance exists.

        if (!qinfo.d_queue_sp->storage()->isEmpty()) {
            BSLS_ASSERT_SAFE(0 == qinfo.d_queueExpirationTimestampMs);
            continue;  // CONTINUE
        }

        // Queue has no outstanding messages.

        bool nothingOutstanding =
            queueContextSp->d_liveQInfo.d_pending.empty() && qinfo.isIdle();

        if (!nothingOutstanding) {
            // Something is outstanding on the queue, can't mark it for gc.

            BSLS_ASSERT_SAFE(0 == qinfo.d_queueExpirationTimestampMs);
            continue;  // CONTINUE
        }

        if (immediate) {
            // Nothing outstanding on the queue, and immediate gc has been
            // requested.

            queuesToGc.push_back(it);
            continue;  // CONTINUE
        }

        if (0 == qinfo.d_queueExpirationTimestampMs) {
            // Queue has nothing outstanding, and doesn't have a valid
            // expiration timestamp.  Update it to be gc'd at some point in
            // future.

            qinfo.d_queueExpirationTimestampMs = currentTimestampMs +
                                                 d_clusterData_p
                                                     ->clusterConfig()
                                                     .queueOperations()
                                                     .keepaliveDurationMs();
            continue;  // CONTINUE
        }

        // Queue has a valid expiration timestamp.

        BSLS_ASSERT_SAFE(0 == qinfo.d_numHandleCreationsInProgress);
        BSLS_ASSERT_SAFE(0 == qinfo.d_numQueueHandles);
        BSLS_ASSERT_SAFE(queueContextSp->d_liveQInfo.d_pending.empty());
        BSLS_ASSERT_SAFE(0 == queueContextSp->d_liveQInfo.d_inFlight);
        // We can assert on 'nothingOutstanding' above, but asserting on
        // individual fields will be useful for debugging if the assert
        // fires.

        if (currentTimestampMs < qinfo.d_queueExpirationTimestampMs) {
            continue;  // CONTINUE
        }

        // Queue can be gc'd.

        queuesToGc.push_back(it);
    }

    if (queuesToGc.empty()) {
        return rc_SUCCESS;  // RETURN
    }

    if (!d_clusterData_p->electorInfo().isSelfActiveLeader()) {
        // Only the leader can broadcast a QueueUnAssignmentAdvisory (it
        // generates the sequence numbers).  In Raft mode the partition
        // primary need not be the leader, so a non-leader primary -- which is
        // the node that detects a queue as GC-able -- asks the leader to
        // unassign each expired queue.  The queue is removed locally when the
        // leader's advisory commits ('onQueueUnassigned').
        //
        // If there is no active leader to ask (or self is the not-yet-active
        // leader), there is nothing to do now; GC will be retried once an
        // active leader is present.
        if (!d_clusterData_p->electorInfo().hasActiveLeader() ||
            d_clusterData_p->electorInfo().isSelfLeader()) {
            return rc_SELF_IS_NOT_LEADER;  // RETURN
        }

        for (size_t i = 0; i < queuesToGc.size(); ++i) {
            QueueContextMapIter&  qit            = queuesToGc[i];
            const QueueContextSp& queueContextSp = qit->second;

            BMQ_LOGTHROTTLE_INFO
                << d_cluster_p->description()
                << ": requesting leader to unassign expired queue ["
                << qit->first << "] assigned to Partition ["
                << queueContextSp->partitionId() << "].";

            requestQueueUnassignment(queueContextSp);
        }

        return rc_SUCCESS;  // RETURN
    }

    for (size_t i = 0; i < queuesToGc.size(); ++i) {
        QueueContextMapIter& qit = queuesToGc[i];
        // Hold the context by value: a single-node cluster commits the
        // unassignment inline below, which may erase it from 'd_queues'.
        QueueContextSp         queueContextSp = qit->second;
        const int              pid            = queueContextSp->partitionId();
        const bmqt::Uri        uriCopy        = qit->first;
        const mqbu::StorageKey keyCopy        = queueContextSp->key();

        BSLS_ASSERT_SAFE(qit != d_queues.end());

        if (d_cluster_p->isRaftEnabled() &&
            d_clusterState_p->availability().appliedLeaseId(pid) !=
                d_clusterState_p->partition(pid).primaryLeaseId()) {
            // The leaseId this node applied from the CSL differs from the
            // term this node's partition Raft reported.  Skip the queue, as
            // 'processQueueUnassignmentRequest' does.  GC retries the queue
            // later.
            continue;  // CONTINUE
        }

        BMQ_LOGTHROTTLE_INFO << d_cluster_p->description()
                             << ": Garbage-collecting queue [" << uriCopy
                             << "], queueKey [" << keyCopy << "] assigned to "
                             << "Partition [" << pid << "] as it has expired.";

        // Populate 'QueueUnAssignmentAdvisory'
        bdlma::LocalSequentialAllocator<1024>    localAlloc(d_allocator_p);
        bmqp_ctrlmsg::ControlMessage             controlMsg(&localAlloc);
        bmqp_ctrlmsg::QueueUnAssignmentAdvisory& queueAdvisory =
            controlMsg.choice()
                .makeClusterMessage()
                .choice()
                .makeQueueUnAssignmentAdvisory();

        mqbc::ClusterUtil::populateQueueUnAssignmentAdvisory(
            &queueAdvisory,
            d_clusterData_p,
            uriCopy,
            keyCopy,
            pid,
            *d_clusterState_p);

        // Apply 'QueueUnAssignmentAdvisory' to CSL, and mark the unassignment
        // in flight only if that worked: an advisory that was never proposed
        // brings no commit to clear it.
        if (0 == d_clusterStateManager_p->unassignQueue(queueAdvisory)) {
            mqbc::ClusterUtil::setPendingUnassignment(d_clusterState_p,
                                                      *d_clusterData_p,
                                                      uriCopy);
        }

        // The queue gets removed from 'd_queue' in 'onQueueUnassigned' only.
        // No more GC attempts while the unassignment marker is set for this
        // term, so the queue is left until another primary GCs.
    }

    return rc_SUCCESS;  // RETURN
}

bool ClusterQueueHelper::hasActiveQueue(const bsl::string& domainName)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const mqbc::ClusterState::DomainStates& domainStates =
        d_clusterState_p->domainStates();

    DomainStatesCIter domCit = domainStates.find(domainName);

    if (domCit == domainStates.end()) {
        return false;  // RETURN
    }

    const UriToQueueInfoMap& queuesInfoPerDomain =
        domCit->second->queuesInfo();

    for (UriToQueueInfoMapCIter qCit = queuesInfoPerDomain.cbegin();
         qCit != queuesInfoPerDomain.cend();
         ++qCit) {
        QueueContextMapConstIter queueContextCIt = d_queues.find(
            qCit->second->uri());

        if (queueContextCIt == d_queues.end()) {
            continue;
        }

        if (!queueContextCIt->second->d_liveQInfo.isIdle()) {
            return true;  // RETURN
        }
    }

    return false;  // RETURN
}

int ClusterQueueHelper::numPendingReopenQueueRequests() const
{
    int sum = 0;
    for (ReopenCycles::const_iterator cit = d_reopenCycles.begin();
         cit != d_reopenCycles.end();
         ++cit) {
        sum += cit->second.use_count();
    }
    return sum;
}

void ClusterQueueHelper::loadQueuesInfo(mqbcmd::StorageContent* out) const
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    bsl::vector<mqbcmd::StorageQueueInfo>& queuesInfo = out->storages();
    queuesInfo.reserve(d_queues.size());
    for (QueueContextMapConstIter it = d_queues.begin(); it != d_queues.end();
         ++it) {
        queuesInfo.resize(queuesInfo.size() + 1);
        mqbcmd::StorageQueueInfo& queueInfo = queuesInfo.back();
        bmqu::MemOutStream        os;
        os << it->second->key();
        queueInfo.queueKey()        = os.str();
        queueInfo.partitionId()     = it->second->partitionId();
        queueInfo.internalQueueId() = it->second->d_liveQInfo.d_id;
        queueInfo.queueUri()        = it->second->uri().asString();
    }
}

void ClusterQueueHelper::loadState(
    mqbcmd::ClusterQueueHelper* clusterQueueHelper) const
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    clusterQueueHelper->clusterName()  = d_cluster_p->name();
    clusterQueueHelper->locality()     = (d_cluster_p->isRemote()
                                              ? mqbcmd::Locality::REMOTE
                                              : mqbcmd::Locality::LOCAL);
    clusterQueueHelper->numQueues()    = d_queues.size();
    clusterQueueHelper->numQueueKeys() = d_clusterState_p->queueKeys().size();
    clusterQueueHelper->numPendingReopenQueueRequests() =
        numPendingReopenQueueRequests();
    // Domains
    clusterQueueHelper->domains().resize(
        d_clusterState_p->domainStates().size());
    int dmnIdx = 0;
    for (mqbc::ClusterState::DomainStatesCIter cit =
             d_clusterState_p->domainStates().cbegin();
         cit != d_clusterState_p->domainStates().cend();
         ++cit, ++dmnIdx) {
        mqbcmd::ClusterDomain& clusterDomain =
            clusterQueueHelper->domains()[dmnIdx];
        clusterDomain.name()              = cit->first;
        clusterDomain.numAssignedQueues() = cit->second->numAssignedQueues();
        clusterDomain.loaded()            = cit->second->domain() != 0;
    }

    // Queues
    clusterQueueHelper->queues().resize(d_queues.size());
    int qIdx = 0;
    for (QueueContextMapConstIter it = d_queues.begin(); it != d_queues.end();
         ++it, ++qIdx) {
        const QueueLiveState&                  info = it->second->d_liveQInfo;
        const bsl::vector<OpenQueueContextSp>& contexts =
            it->second->d_liveQInfo.d_pending;
        const int pid = it->second->partitionId();

        // Queue URI
        mqbcmd::ClusterQueue& clusterQueue =
            clusterQueueHelper->queues()[qIdx];
        clusterQueue.uri() = it->first.asString();
        clusterQueue.id()  = info.d_id;

        // Info
        clusterQueue.numInFlightContexts() =
            it->second->d_liveQInfo.d_inFlight;
        clusterQueue.isAssigned()         = isQueueAssigned(*(it->second));
        clusterQueue.isPrimaryAvailable() = isQueuePrimaryAvailable(
            *(it->second));

        clusterQueue.subIds().resize(info.d_subQueueIds.size());
        int sIdx = 0;
        for (StreamsMap::const_iterator citer = info.d_subQueueIds.begin();
             citer != info.d_subQueueIds.end();
             ++citer) {
            clusterQueue.subIds()[sIdx].subId() = citer->subId();
            clusterQueue.subIds()[sIdx].appId() = citer->appId();
            ++sIdx;
        }

        clusterQueue.partitionId() = pid;
        bmqu::MemOutStream os;
        if (pid != mqbi::Storage::k_INVALID_PARTITION_ID) {
            mqbnet::ClusterNode* primary =
                d_clusterState_p->partition(pid).primaryNode();
            if (primary) {
                os << " (primary: " << primary->nodeDescription() << ")";
            }
            else {
                os << " (*NO* primary)";
            }
            clusterQueue.primaryNodeDescription().makeValue(os.str());
            os.reset();
        }

        os << it->second->key();
        clusterQueue.key() = os.str();
        os.reset();
        clusterQueue.isCreated() = info.d_queue_sp;

        // Contexts
        clusterQueue.contexts().resize(contexts.size());
        for (size_t ctxId = 0; ctxId != contexts.size(); ++ctxId) {
            const OpenQueueContext& context = *contexts[ctxId];
            os << context.d_handleParameters;
            clusterQueue.contexts()[ctxId].queueHandleParametersJson() =
                os.str();
            os.reset();
        }
    }
}

void ClusterQueueHelper::convertToLocal(const QueueContextSp& queueContext,
                                        mqbi::Domain*         domain)
{
    // Unlike 'createQueue', this does not wait for the registration to
    // complete: 'RootQueueEngine::initializeAppId' creates an App whose
    // storage has not arrived yet unauthorized and 'registerStorage'
    // authorizes it when it does.
    d_storageManager_p->registerQueue(
        queueContext->uri(),
        queueContext->key(),
        queueContext->partitionId(),
        queueContext->d_stateQInfo_sp->appInfos(),
        domain);

    // Convert the queue from remote to local instance.  The id and
    // 'd_subQueueIds' are deliberately kept: both are this node's own and
    // outlive the role, so the queue can convert back if primaryship moves
    // away again.
    queueContext->d_liveQInfo.d_queue_sp->convertToLocal();
}

void ClusterQueueHelper::match(bsl::vector<bsl::string>*          added,
                               bsl::vector<bsl::string>*          removed,
                               const mqbc::ClusterStateQueueInfo& state,
                               const mqbconfm::QueueMode& domainConfig) const
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BSLS_ASSERT_SAFE(added);
    BSLS_ASSERT_SAFE(removed);

    if (!domainConfig.isFanoutValue()) {
        return;
    }

    bsl::unordered_set<bsl::string> inTheConfig(
        domainConfig.fanout().appIDs().cbegin(),
        domainConfig.fanout().appIDs().cend(),
        d_allocator_p);

    for (AppInfos::const_iterator citInTheState = state.appInfos().begin();
         citInTheState != state.appInfos().end();
         ++citInTheState) {
        const bsl::string& appId = citInTheState->first;
        bsl::unordered_set<bsl::string>::const_iterator citInTheConfig =
            inTheConfig.find(appId);

        if (citInTheConfig == inTheConfig.end()) {
            // TODO: handle dynamic App
            BALL_LOG_ERROR << d_cluster_p->description()
                           << " removing extra App '" << appId
                           << "' in the Cluster State of '" << state.uri()
                           << "'";
            removed->push_back(appId);
        }
        else {
            inTheConfig.erase(citInTheConfig);
        }
    }
    for (bsl::unordered_set<bsl::string>::const_iterator citInTheConfig =
             inTheConfig.begin();
         citInTheConfig != inTheConfig.end();
         ++citInTheConfig) {
        const bsl::string& appId = *citInTheConfig;
        // TODO: handle dynamic App
        BALL_LOG_ERROR << d_cluster_p->description() << " adding missing App '"
                       << appId << "' in the Cluster State of '" << state.uri()
                       << "'";

        added->push_back(appId);
    }
}

}  // close package namespace
}  // close enterprise namespace
