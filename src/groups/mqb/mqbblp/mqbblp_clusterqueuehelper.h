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

#ifndef INCLUDED_MQBBLP_CLUSTERQUEUEHELPER
#define INCLUDED_MQBBLP_CLUSTERQUEUEHELPER

/// @file mqbblp_clusterqueuehelper.h
///
/// @brief Provide a mechanism to manage queues on a cluster.
///
/// Thread Safety                           {#mqbblp_clusterqueuehelper_thread}
/// =============
///
///
/// @note This entire component's code is *serialized* and only executes inside
///       the *dispatcher* thread.  That is, *every* method, unless explicitly
///       stated, should be executed by the dispatcher thread.

// MQB
#include <mqbc_clusterdata.h>
#include <mqbc_clustermembership.h>
#include <mqbc_clusterstate.h>
#include <mqbc_electorinfo.h>
#include <mqbcfg_messages.h>
#include <mqbconfm_messages.h>
#include <mqbi_cluster.h>
#include <mqbi_clusterstatemanager.h>
#include <mqbi_domain.h>
#include <mqbi_queue.h>
#include <mqbs_datastore.h>
#include <mqbs_filestoreprotocol.h>
#include <mqbu_storagekey.h>

// BMQ
#include <bmqio_status.h>
#include <bmqp_ctrlmsg_messages.h>
#include <bmqp_queueinfo.h>
#include <bmqt_uri.h>

// BDE
#include <ball_log.h>
#include <bsl_functional.h>
#include <bsl_iosfwd.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_unordered_map.h>
#include <bsl_unordered_set.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bslma_allocator.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_assert.h>
#include <bsls_atomic.h>
#include <bsls_keyword.h>
#include <bsls_systemtime.h>
#include <bsls_timeinterval.h>
#include <bsls_types.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace mqbcmd {
class ClusterQueueHelper;
class StorageContent;
}
namespace mqbi {
class StorageProvider;
}
namespace mqbnet {
class ClusterNode;
}

namespace mqbblp {
// ========================
// class ClusterQueueHelper
// ========================

/// Mechanism to manage queues on a cluster.
class ClusterQueueHelper BSLS_KEYWORD_FINAL
: public mqbc::ClusterStateObserver,
  public mqbc::ClusterMembershipObserver,
  public mqbc::ElectorInfoObserver {
  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBBLP.CLUSTERQUEUEHELPER");

  public:
    // TYPES

    /// Signature of a `void` callback method.
    typedef bsl::function<void(void)> VoidFunctor;

    struct StopContext {
        mqbnet::ClusterNode*         d_peer;
        bmqp_ctrlmsg::ControlMessage d_response;
        VoidFunctor                  d_callback;
        /// link StopContext for the same node
        bsl::shared_ptr<StopContext> d_previous_sp;

        // TRAITS
        BSLMF_NESTED_TRAIT_DECLARATION(StopContext, bslma::UsesBslmaAllocator)

        // CREATORS
        StopContext(mqbnet::ClusterNode* source,
                    const VoidFunctor&   callback,
                    bslma::Allocator*    allocator);
    };

  private:
    // PRIVATE TYPES
    /// Not const: the same object the cluster state holds, and a queue
    /// awaiting unassignment is reconsidered through it.
    typedef bsl::shared_ptr<mqbc::ClusterStateQueueInfo>
        ClusterStateQueueInfoCSp;

    struct OpenQueueContext;

    /// Private struct holding attributes related to a substream of a queue.
    struct SubQueueContext {
        /// State of the upstream for the given subStream
        enum Enum {
            /// Answer Close/Configure requests immediately.  RelayQueueEngine
            /// caches new Configuration coming from Clients.  Close requests
            /// subtracts the read/write counts and if they drop to zeroes,
            /// removes the subStream.
            k_CLOSED,
            /// Reopen response is pending.  Buffer Close requests and send
            /// them upon response.  Answer (cached) Configure requests
            /// immediately.  Note, this is different from the treatment of
            /// Close.
            k_REOPENING,
            /// Send requests upstream.
            k_OPEN,
            /// Reopen has failed.
            k_FAILED
        };

        //  This code relies on the fact that there can NOT be a Close request
        //  before corresponding Open response.
        //  There are 3 sets:  Opened, PendingClose, PendingOpen
        //  -   Reopen applies to the Opened set
        //  -   PendingClose is a subset of Opened.
        //  -   Can execute PendingClose before PendingOpen but not before
        //      Reopen
        //
        //  The order of execution when reopening
        //  1.  Set the state to k_CLOSED which blocks Open requests,
        //      subtract counters on Close without sending Close request
        //  2.  Once there are no Open requests in flight, set the state to
        //      k_REOPENING which blocks Close requests, send Reopen request.
        //  3.  On Reopen success, set the state to k_OPEN which unblocks Close
        //      and Open requests.
        //      Attempt to Send all cached Close,
        //      Attempt to Send all cached Open
        //
        //  4.  On Reopen failure, set the state to k_CLOSED which unblocks
        //      Close and still blocks Open requests.
        //      Attempt to Send all cached Close

        struct PendingClose {
            const bmqp_ctrlmsg::QueueHandleParameters   d_handleParameters;
            const mqbi::Cluster::HandleReleasedCallback d_callback;

            PendingClose(const bmqp_ctrlmsg::QueueHandleParameters&   hp,
                         const mqbi::Cluster::HandleReleasedCallback& cb)
            : d_handleParameters(hp)
            , d_callback(cb)
            {
                // NOTHING
            }
        };

        bmqp_ctrlmsg::QueueHandleParameters d_parameters;

        /// State of the upstream.
        Enum d_state;

        /// The Reopening logic blocks all new Open requests and waits for
        /// all pending Open responses before sending Reopen request.
        int d_numOpenRequestsInFlight;

        bsl::vector<PendingClose> d_pendingCloseRequests;

        /// To assist with discerning obsolete ReOpen requests when cluster
        /// state (restoreStateHelper) flaps.
        bsls::Types::Uint64 d_generationCount;

        bdlmt::EventScheduler::EventHandle d_reopenRetryHandle;

        SubQueueContext(
            const bmqt::Uri&                                         uri,
            const bdlb::NullableValue<bmqp_ctrlmsg::SubQueueIdInfo>& info,
            bslma::Allocator*                                        a)
        : d_state(k_OPEN)
        , d_numOpenRequestsInFlight(0)
        , d_pendingCloseRequests(a)
        , d_generationCount(0)
        {
            d_parameters.uri()       = uri.asString();
            d_parameters.subIdInfo() = info;
        }
    };

    /// Map of {appId, subQueueId} combinations to their substream-specific
    /// (appId, subQueueId) context.
    typedef bmqp::QueueInfo<SubQueueContext> StreamsMap;

    /// Publicly visible struct holding all live information related to a
    /// queue.
    struct QueueLiveState {
      public:
        // PUBLIC DATA

        // Upstream id of the queue (@bbref{mqbi::Queue::k_UNASSIGNED_QUEUE_ID}
        // if unassigned)
        unsigned int d_id;

        // Map of subQueueIds and appId associated with an open (or
        // pending-open) subStream of the queue to a context of the subStream
        // (holding some related state)
        StreamsMap d_subQueueIds;

        // Next upstream subQueueId for a subStream of the queue
        unsigned int d_nextSubQueueId;

        // Queue created (null if no queue created yet)
        bsl::shared_ptr<mqbi::Queue> d_queue_sp;

        // Number of queue handles associated with this queue.
        int d_numQueueHandles;

        // Number of handle-creations in progress. This counter is incremented
        // every time `createQueue` is invoked (because currently in the
        // "open-queue" work flow, a handle creation is always preceded by
        // `createQueue`.  This counter is decremented in
        // `onQueueHandleCreated`. This counter is used in this manner:
        // `d_numQueueHandles` is decremented in `onQueueHandleDestroyed`.  If
        // that counter goes to zero and this flag is also zero, then and only
        // then will a primary node deleted the queue (assuming pending context
        // and in-flight requests are zero).
        int d_numHandleCreationsInProgress;

        // Timestamp (high resolution timer) in milliseconds after which queue
        // will expire.  Zero if queue cannot expire (because it has non-zero
        // messages or handles or both).
        bsls::Types::Int64 d_queueExpirationTimestampMs;

        bsl::vector<bsl::shared_ptr<OpenQueueContext> > d_pending;
        // List of all open queue pending contexts which are awaiting for a
        // next step on the queue (assignment, ...).

        /// An open-queue call parked in `createQueue` because this node's
        /// local storage/app for the queue was not yet registered (Raft-mode:
        /// storage creation is only applied once the underlying log entry
        /// commits).  Re-attempted in full from
        /// `ClusterQueueHelper::onStorageReady` once storage is ready.
        struct StoragePendingContext {
            bsl::shared_ptr<OpenQueueContext> d_context;
            bmqp_ctrlmsg::OpenQueueResponse   d_openQueueResponse;

            /// Null when parked as primary.
            mqbnet::ClusterNode* d_upstreamNode;

            /// `currentGenCount` when parked.  `d_openQueueResponse` and
            /// `d_upstreamNode` are valid only while `d_generationCount`
            /// equals `currentGenCount`.
            bsls::Types::Uint64 d_generationCount;
        };

        bsl::vector<StoragePendingContext> d_storagePendingContexts;
        // List of 'createQueue' calls parked awaiting local storage/app
        // readiness.  See 'StoragePendingContext'.

        bsl::vector<VoidFunctor> d_pendingUpdates;
        // Operations pending QueueUpdate.

        // Number of in flight contexts, that is the number of contexts for
        // which `d_callback` has not yet been called. Note that this may be
        // different than `d_pending.size()` because the `d_pending` vector
        // doesn't contain the requests which have been sent and are awaiting
        // an answer (those contexts are stored through binding in the response
        // callback).
        int d_inFlight;

        /// Number of requests that have been send to reopen the queues after
        /// active node switch or primary switch.  Incremented when sending a
        /// ReopenQueue request, and decremented either upon configure queue
        /// response if Reopen request succeeds or Reopen response otherwise.
        int d_numReopenQueueRequests;

        /// `true` while a scheduled event to retry `d_pending` is
        /// outstanding.  `d_openQueueRetryHandle` stays set after the event
        /// fires, so it cannot answer this.
        bool d_openQueueRetryScheduled;

        /// `primaryLeaseId` that `requestQueueUnassignment` sent its
        /// `QueueUnassignmentRequest` under, `0` if it sent none.  The request
        /// cannot commit once the partition has another primary -- the leader
        /// refuses it with `e_SOURCE_NOT_PRIMARY` -- so a value the partition
        /// has moved past no longer holds the queue.
        unsigned int d_unassignmentRequestLeaseId;

        bdlmt::EventScheduler::EventHandle d_openQueueRetryHandle;

      public:
        // TRAITS
        BSLMF_NESTED_TRAIT_DECLARATION(QueueLiveState,
                                       bslma::UsesBslmaAllocator)

        // CREATORS

        /// Create a new object using the specified `allocator`.
        explicit QueueLiveState(bslma::Allocator* allocator);

        // NOT IMPLEMENTED
        /// QueueContext owns `bsls::AtomicInt` that cannot be
        /// copy-constructed.
        QueueLiveState(const QueueLiveState&) BSLS_KEYWORD_DELETED;
        QueueLiveState& operator=(const QueueLiveState&) BSLS_KEYWORD_DELETED;

        // MANIPULATORS

        /// Reset the `id`, `partitionId`, `key` and `queue` members of this
        /// object.  Note that `uri` is left untouched because it is an
        /// invariant member of a given instance of such a QueueInfo object.
        void resetButKeepPending();

        // ACCESSORS
        /// Return `false` if there is a handle or handle creation in progress.
        bool isIdle() const;
    };

    typedef bsl::unordered_map<const mqbnet::ClusterNode*,
                               bsl::weak_ptr<StopContext> >
        StopContexts;

  private:
    // FORWARD DECLARE
    struct QueueContext;

    // PRIVATE TYPES

    typedef bmqp::RequestManager::RequestSp RequestSp;

    typedef mqbc::ClusterStatePartitionInfo ClusterStatePartitionInfo;

    typedef mqbc::ClusterState::UriToQueueInfoMap      UriToQueueInfoMap;
    typedef mqbc::ClusterState::UriToQueueInfoMapCIter UriToQueueInfoMapCIter;
    typedef mqbc::ClusterState::DomainStates           DomainStates;
    typedef mqbc::ClusterState::DomainStatesCIter      DomainStatesCIter;

    typedef mqbc::ClusterNodeSession::SubQueueInfo CNSSubQueueInfo;
    typedef mqbc::ClusterNodeSession::QueueState   CNSQueueState;
    typedef mqbc::ClusterNodeSession::StreamsMap   CNSStreamsMap;

    typedef mqbc::ClusterNodeSession::QueueHandleMap CNSQueueHandleMap;
    typedef CNSQueueHandleMap::iterator              CNSQueueHandleMapIter;

    typedef mqbc::ClusterMembership::ClusterNodeSessionMapIter
                                                     ClusterNodeSessionMapIter;
    typedef CNSQueueHandleMap::const_iterator        CNSQueueHandleMapCIter;

    /// Structure encapsulating the entire context associated with the open
    /// queue request.  One such context is created per each openQueue
    /// request.
    struct OpenQueueContext {
        // PUBLIC DATA

        /// queueContext associated to this context
        QueueContext* d_queueContext_p;

        /// domain the queue belongs to
        mqbi::Domain* d_domain_p;

        /// parameters requested for the open queue
        bmqp_ctrlmsg::QueueHandleParameters d_handleParameters;

        /// upstream subQueueId
        /// (@bbref{bmqp::QueueId::k_UNASSIGNED_SUBQUEUE_ID} if unassigned)
        unsigned int d_upstreamSubQueueId;

        bsl::shared_ptr<mqbi::QueueHandleRequesterContext> d_clientContext;

        /// Callback to invoke when the queue is
        /// opened (whether success or failure).
        mqbi::Cluster::OpenQueueCallback d_callback;

        // NOT IMPLEMENTED
        OpenQueueContext(const OpenQueueContext&) BSLS_CPP11_DELETED;

        /// Copy constructor and assignment operator are not implemented.
        OpenQueueContext&
        operator=(const OpenQueueContext&) BSLS_CPP11_DELETED;

        OpenQueueContext(
            mqbi::Domain*                              domain,
            const bmqp_ctrlmsg::QueueHandleParameters& handleParameters,
            const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>&
                                                    clientContext,
            const mqbi::Cluster::OpenQueueCallback& callback);

        void setQueueContext(QueueContext* queueContext);

        QueueContext* queueContext() const;
    };

    typedef bsl::shared_ptr<OpenQueueContext> OpenQueueContextSp;

    /// Structure representing all information and context associated to a
    /// queue, whether the queue is opened, being opened, or just aware due
    /// to a leader advisory message.
    struct QueueContext {
      public:
        // PUBLIC DATA

        /// Live queue-related information
        QueueLiveState d_liveQInfo;

        /// Persistent queue information (null if no queue created)
        ClusterStateQueueInfoCSp d_stateQInfo_sp;

      private:
        // DATA

        /// Queue uri
        const bmqt::Uri d_uri;

      public:
        // TRAITS
        BSLMF_NESTED_TRAIT_DECLARATION(QueueContext, bslma::UsesBslmaAllocator)

        // CREATORS

        /// Create a new object representing the queue identified by the
        /// specified `uri` and using the specified `allocator`.
        explicit QueueContext(const bmqt::Uri&  uri,
                              bslma::Allocator* allocator);

        // NOT IMPLEMENTED
        /// QueueContext owns QueueLiveState that cannot be copy-constructed.
        QueueContext(const QueueContext&) BSLS_KEYWORD_DELETED;
        QueueContext& operator=(const QueueContext&) BSLS_KEYWORD_DELETED;

        // ACCESSORS

        /// Return the queue uri associated with this object.
        const bmqt::Uri& uri() const;

        /// Return the queue key associated with this object.
        const mqbu::StorageKey& key() const;

        /// Return the partition id associated with this object.
        int partitionId() const;
    };

    typedef bsl::shared_ptr<QueueContext> QueueContextSp;

    /// Map owning the QueueContexts, indexed by queue Uri.
    typedef bsl::unordered_map<bmqt::Uri, QueueContextSp> QueueContextMap;
    typedef QueueContextMap::iterator                     QueueContextMapIter;
    typedef QueueContextMap::const_iterator QueueContextMapConstIter;

    /// QueueContextByIdMap[queueId] -> queueContext*; only used when remote
    /// queue which have a proper valid unique queueId.
    typedef bsl::unordered_map<int, QueueContext*> QueueContextByIdMap;

    struct PartitionReopenCycle {
        ClusterQueueHelper* d_owner_p;
        bsls::Types::Uint64 d_generationCount;
        int                 d_partitionId;
        bool                d_isSuccess;

        explicit PartitionReopenCycle(ClusterQueueHelper* owner,
                                      bsls::Types::Uint64 generationCount,
                                      int                 partitionId);
        ~PartitionReopenCycle();

        void                setAsFailed();
        bsls::Types::Uint64 generationCount() const;
        int                 partitionId() const;
        bool                isSuccess() const;
    };

    typedef bsl::unordered_map<int, bsl::weak_ptr<PartitionReopenCycle> >
        ReopenCycles;

  private:
    // DATA

    /// Allocator to use
    bslma::Allocator* d_allocator_p;

    /// Not atomic, manipulated only in dispatcher thread.
    unsigned int d_nextQueueId;

    /// Elector term for which `reconcileLeaderQueuesAppIds` has already run,
    /// or 0.  Its trigger, `restoreStateCluster`, is re-entered on every
    /// leader *and* peer-availability transition and is documented as safe to
    /// re-run because the rest of it dedups via reopen cycles.  The reconcile
    /// does not: it diffs the domain config against the cluster state, which
    /// an in-flight update has not reached, and each proposal mints a fresh
    /// appKey (`generateStorageKey` is time-salted and never repeats).  So a
    /// second pass re-proposes the same repair under a different key, and the
    /// loser is rejected with rc -2.  One pass per term is all the repair
    /// needs -- the domain config cannot change while this node leads without
    /// `onDomainReconfigured` covering it.
    bsls::Types::Uint64 d_reconciledElectorTerm;

    /// The non-persistent state of a cluster.
    mqbc::ClusterData* d_clusterData_p;

    /// The state of the cluster associated to this object
    mqbc::ClusterState* d_clusterState_p;

    /// Just a shortcut alias to `d_clusterState_p->cluster()`
    mqbi::Cluster* d_cluster_p;

    /// Cluster state updater to use (legacy: ClusterStateManager, Raft:
    /// ClusterStateRaft)
    mqbi::ClusterStateUpdater* d_clusterStateManager_p;

    /// Storage provider (legacy: StorageManager, Raft:
    /// PartitionRaftManager)
    mqbi::StorageProvider* d_storageManager_p;

    /// Map of all queues.
    QueueContextMap d_queues;

    /// Queues indexed by queueId.  Note that this map is only populated with
    /// the queues which are not local, since local queues all have a 0 id.
    QueueContextByIdMap d_queuesById;

    /// Track the state of partitions upon `restoreState`.
    /// `d_reopenCycles` is non empty if there are either Reopen requests in
    /// progress or some Reopen for some partition has failed.
    /// In the latter case, cluster needs another `restoreState` to heal.
    ReopenCycles d_reopenCycles;

    StopContexts d_stopContexts;

    /// When `true`, this node is shutting down using new shutdown logic.
    /// This can only be true when all cluster nodes support StopRequest V2.
    bsls::AtomicBool d_isShutdownLogicOn;

  private:
    // PRIVATE MANIPULATORS

    /// Return the id to use for a new queue, monitoring and alarming when
    /// it reaches some limits.
    unsigned int getNextQueueId();

    /// Get the next subQueueId for a subStream of the queue corresponding
    /// to the specified `context`.
    unsigned int getNextSubQueueId(const OpenQueueContextSp& context);

    /// If not already assigned, try to assign the queue represented by the
    /// specified `queueContext_sp`, that is give it an id and a partition id.
    /// This method is called regardless of proxy or member, and leader or
    /// replica and will initiate the proper sequence of operation based on the
    /// role of the current node within the cluster.  Return `false`, if the
    /// assignment has failed, return `true` on success or on no ACTIVE leader.
    bool assignQueue(const QueueContextSp& queueContext_sp);

    /// Send a queueAssignment request to the leader, requesting assignment
    /// of the queue with the specified `uri`.  This method is called only
    /// on a non leader node of a cluster member, for a cluster having a
    /// leader.
    void requestQueueAssignment(const bmqt::Uri& uri);

    /// QueueAssignment request response handler, for a queue with the
    /// specified `uri`, and with the request and its associated response in
    /// the specified `requestContext`.
    void onQueueAssignmentResponse(const RequestSp&     requestContext,
                                   const bmqt::Uri&     uri,
                                   mqbnet::ClusterNode* responder);

    /// Send a queueUnassignment request to the leader, requesting unassignment
    /// of the queue in the specified `queueContext`.  This is called only on a
    /// non-leader active primary (which detects the queue as GC-able but
    /// cannot broadcast the QueueUnAssignmentAdvisory itself).
    void requestQueueUnassignment(const QueueContextSp& queueContext);

    /// QueueUnassignment request response handler, for the queue in the
    /// specified `queueContext`, and with the request and its associated
    /// response in the specified `requestContext`.  Best-effort: the queue is
    /// actually removed only when the leader's advisory commits
    /// (`onQueueUnassigned`).
    void onQueueUnassignmentResponse(const RequestSp&      requestContext,
                                     const QueueContextSp& queueContext,
                                     mqbnet::ClusterNode*  responder);

    /// Method invoked when the queue in the specified `queueContext` has
    /// been assigned; to resume the operation on any pending contexts.
    void onQueueContextAssigned(const QueueContextSp& queueContext);

    /// Upon Reopen response, process pending Close requests (if any) for the
    /// specified `queueContext` and the specified `sqit`.  Notify queue and
    /// send Configure request if needed to the specified `activeNode` using
    /// the specified `cycle`.  If there are no more pending Reopen queue
    /// requests, process all pending Open queue requests.
    void finishReopening(QueueContext*        queueContext,
                         StreamsMap::iterator sqit,
                         mqbnet::ClusterNode* activeNode,
                         const bsl::shared_ptr<PartitionReopenCycle>& cycle);

    /// Process pending contexts, if any, from the specified `queueContext`.
    void processPendingContexts(QueueContext* queueContext);

    /// Move every `d_storagePendingContexts` entry of the specified
    /// `queueContext` whose `d_generationCount` differs from
    /// `currentGenCount` into `d_pending`.  For a replica-side entry, first
    /// subtract the entry's handle parameters from
    /// `SubQueueContext::d_parameters`.  This is to avoid replaying an open
    /// with the response of a stale primary (a queue with no handle at the
    /// current primary).
    void restartStaleStoragePending(QueueContext* queueContext);

    /// Call `createQueue` again for every `d_storagePendingContexts` entry of
    /// the specified `queueContext`.
    void replayStoragePending(QueueContext* queueContext);

    /// Buffer the specified `context` and arrange for the pending contexts
    /// of the specified `queueContext` to be processed after
    /// `k_OPEN_QUEUE_RETRY_MS`, unless something else drains them first.
    void scheduleOpenQueueRetry(QueueContext*             queueContext,
                                const OpenQueueContextSp& context);

    /// Enqueue `onOpenQueueRetryDispatched` for the queue with the specified
    /// canonical `uri`.
    void onOpenQueueRetry(const bmqt::Uri& uri);

    void onOpenQueueRetryDispatched(const bmqt::Uri& uri);

    /// Process the open queue request represented by the specified
    /// `context`: that is, depending on the cluster mode and queue
    /// assignment, either send an open queue request or create the queue.
    /// The queue must have been assigned at this point.
    void processOpenQueueRequest(const OpenQueueContextSp& context);

    /// Send an open queue request for the queue and its associated
    /// parameter as contained in the specified `context` to the primary
    /// node in charge of the queue.  The queue must have been assigned at
    /// this point, and the current machine must either be a proxy, or not
    /// the primary of the queue.
    void sendOpenQueueRequest(const OpenQueueContextSp& context);

    /// Send an open queue request for the queue and its associated
    /// parameters as contained in the specified `requestContext` to the
    /// specified `activeNode` having the specified `generationCount` acting
    /// as the active node in charge of the queue, and return the status
    /// code of sending the request.  The queue must have been successfully
    /// assigned at this point, and the current machine must either be a
    /// proxy, or not the primary of the queue.
    ///
    /// THREAD: This method is called from the Cluster's dispatcher thread.
    bmqt::GenericResult::Enum
    sendReopenQueueRequest(QueueContext*        queueContext,
                           SubQueueContext*     subQueueContext,
                           mqbnet::ClusterNode* activeNode,
                           const bsl::shared_ptr<PartitionReopenCycle>& cycle,
                           int numAttempts);

    /// Assign the upstream subQueueId in the specified `context`.  If the
    /// queue has already been opened with the appId in the `context`,
    /// assign the upstream subQueueId which was previously generated for
    /// that appId.  Otherwise, generate and assign new unique id.
    void assignUpstreamSubqueueId(const OpenQueueContextSp& context);

    /// Response callback of an open queue request, in the specified
    /// `context` and with the request and its associated response in the
    /// specified `requestContext`.
    void onOpenQueueResponse(const RequestSp&          requestContext,
                             const OpenQueueContextSp& context,
                             mqbnet::ClusterNode*      responder);

    /// Response callback of an open queue request, that was sent due to the
    /// state being restored, with the request and its associated response
    /// in the specified `requestContext`.
    void
    onReopenQueueResponse(const RequestSp&     requestContext,
                          mqbnet::ClusterNode* activeNode,
                          const bsl::shared_ptr<PartitionReopenCycle>& cycle,
                          int numAttempts);

    /// Response callback of a configure queue request, that was sent due to
    /// the state being restored, with the request and its associated
    /// response in the specified `requestContext`.
    void onConfigureQueueResponse(
        const RequestSp&                                   requestContext,
        const bmqt::Uri&                                   uri,
        const bmqp_ctrlmsg::StreamParameters&              streamParameters,
        bsls::Types::Uint64                                generationCount,
        const mqbi::QueueHandle::HandleConfiguredCallback& callback);

    void onReopenQueueRetry(const RequestSp&     requestContext,
                            mqbnet::ClusterNode* activeNode,
                            const bsl::shared_ptr<PartitionReopenCycle>& cycle,
                            int numAttempts);

    void onReopenQueueRetryDispatched(
        const RequestSp&                             requestContext,
        mqbnet::ClusterNode*                         activeNode,
        const bsl::shared_ptr<PartitionReopenCycle>& cycle,
        int                                          numAttempts);

    /// Custom deleter of the openQueue confirmationCookie (in the specified
    /// `value`), for an open queue from the specified `request`.
    void onOpenQueueConfirmationCookieReleased(
        mqbi::OpenQueueContext*                    value,
        const bmqp_ctrlmsg::QueueHandleParameters& handleParameters);

    /// Final part of the open queue pipeline for the specified `context`:
    /// create the queue object using the specified `openQueueResponse` and
    /// invoke the requester's callback with the result.  Return true on
    /// success, false otherwise.  Note that `upstreamNode` will be null if
    /// this method is invoked at the primary node; for every other node,
    /// `upstreamNode` will represent the node to which open-queue request
    /// was sent.
    bool createQueue(const OpenQueueContextSp&              context,
                     const bmqp_ctrlmsg::OpenQueueResponse& openQueueResponse,
                     mqbnet::ClusterNode*                   upstreamNode);

    /// Factory method that will create the right type of queue (whether
    /// RemoteQueue or Queue) based on the current cluster configuration,
    /// for the queue in represented by the specified `context`.  Queue
    /// properties will be validated against routingCfg in the specified
    /// `openQueueResponse`.  Return a pointer to the queue on success, or a
    /// null pointer and populate the specified `errorDescription` on error.
    /// Note that if the queue was already created, the factory will reuse
    /// it instead of creating a new one.
    bsl::shared_ptr<mqbi::Queue> createQueueFactory(
        bsl::ostream&                          errorDescription,
        const OpenQueueContext&                context,
        const bmqp_ctrlmsg::OpenQueueResponse& openQueueResponse);

    void onHandleReleased(const bsl::shared_ptr<mqbi::QueueHandle>& handle,
                          const mqbi::QueueHandleReleaseResult&     result,
                          const bmqp_ctrlmsg::ControlMessage&       request,
                          mqbc::ClusterNodeSession*                 requester);
    void onHandleReleasedDispatched(
        const bsl::shared_ptr<mqbi::QueueHandle>& handle,
        const mqbi::QueueHandleReleaseResult&     result,
        const bmqp_ctrlmsg::ControlMessage&       request,
        mqbc::ClusterNodeSession*                 requester);

    void
         onHandleConfigured(const bmqp_ctrlmsg::Status&           status,
                            const bmqp_ctrlmsg::StreamParameters& streamParameters,
                            const bmqp_ctrlmsg::ControlMessage&   request,
                            mqbc::ClusterNodeSession*             requester);
    void onHandleConfiguredDispatched(
        int                                   qId,
        const bmqp_ctrlmsg::StreamParameters& streamParameters,
        mqbc::ClusterNodeSession*             requester);

    void onGetDomain(const bmqp_ctrlmsg::Status&         status,
                     mqbi::Domain*                       domain,
                     const bmqp_ctrlmsg::ControlMessage& request,
                     mqbc::ClusterNodeSession*           requester,
                     int                                 requesterId);

    /// Callback invoked in response to an open domain query (in the
    /// specified `request`) made to the domain factory on behalf of the
    /// specified `requester` with the specified `requesterId`.  If the
    /// specified `status` is SUCCESS, the request was success and the
    /// specified `domain` contains a pointer to the result; otherwise
    /// `status` contains the category, error code and description of the
    /// failure.
    void onGetDomainDispatched(const bmqp_ctrlmsg::Status&         status,
                               mqbi::Domain*                       domain,
                               const bmqp_ctrlmsg::ControlMessage& request,
                               mqbc::ClusterNodeSession*           requester,
                               const int requesterId);

    void onGetQueueHandle(
        const bmqp_ctrlmsg::Status&                status,
        mqbi::QueueHandle*                         queueHandle,
        const OpenQueueContextSp&                  context,
        const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
        const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie);

    /// Callback invoked in response to an open queue request to the domain
    /// (in the specified `request`).  If the specified `status` is SUCCESS,
    /// the request was success and the specified `queueHandle` contains the
    /// handle representing the queue that was allocated for this specified
    /// `requester` session having the specified `requesterId`, and the
    /// specified `confirmationCookie` a cookie that must be set to `true`
    /// to indicate receiving and processing of that response; otherwise
    /// `status` contains the category, error code and description of the
    /// failure.  The `queueHandle` must be released once no longer needed.
    void onGetQueueHandleDispatched(
        const bmqp_ctrlmsg::Status&                status,
        mqbi::QueueHandle*                         queueHandle,
        const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
        const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie,
        const bmqp_ctrlmsg::ControlMessage&        request,
        mqbc::ClusterNodeSession*                  requester,
        const int                                  requesterId);

    void
    reconfigureCallback(const bmqp_ctrlmsg::Status&           status,
                        const bmqp_ctrlmsg::StreamParameters& streamParameters,
                        const bsl::shared_ptr<PartitionReopenCycle>& cycle);

    /// Upon completion of queue reopening, if the specified `queueContext`
    /// references a queue, notify the queue about success or failure
    /// indicated by the specified `isOpen`.  The queue either retransmits
    /// pending PUTs and CONFIRMS or NACKs pending PUTs.
    void notifyQueue(QueueContext*       queueContext,
                     unsigned int        upstreamSubQueueId,
                     bsls::Types::Uint64 generationCount,
                     bool                isOpen,
                     bool                isWriterOnly = false);

    void configureQueueDispatched(
        const bmqt::Uri&                                   uri,
        unsigned int                                       queueId,
        unsigned int                                       upstreamSubQueueId,
        const bmqp_ctrlmsg::StreamParameters&              streamParameters,
        const mqbi::QueueHandle::HandleConfiguredCallback& callback);

    void closeQueueDispatched(
        const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
        unsigned int                                 upstreamSubQueueId,
        const mqbi::Cluster::HandleReleasedCallback& callback);

    void onCloseQueueResponse(
        const RequestSp&                             requestContext,
        const mqbi::Cluster::HandleReleasedCallback& callback);

    void onConversionToRemoteDispatched(
        mqbi::Queue*                               queue,
        const bmqp_ctrlmsg::QueueHandleParameters& handleParameters);

    void onQueueHandleCreatedDispatched(mqbi::Queue*     queue,
                                        const bmqt::Uri& uri,
                                        bool             handleCreated);

    void onQueueHandleDestroyedDispatched(mqbi::Queue*     queue,
                                          const bmqt::Uri& uri);

    bool sendConfigureQueueRequest(
        const bmqp_ctrlmsg::StreamParameters&              streamParameters,
        int                                                queueId,
        const bmqt::Uri&                                   uri,
        const mqbi::QueueHandle::HandleConfiguredCallback& callback,
        bool                 isReconfigureRequest,
        mqbnet::ClusterNode* upstreamNode,
        bsls::Types::Uint64  generationCount,
        unsigned int         subId);

    void sendCloseQueueRequest(
        const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
        StreamsMap::iterator&                        itSubStream,
        const int                                    pid,
        const mqbi::Cluster::HandleReleasedCallback& callback);

    void sendCloseQueueRequest(
        const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
        const mqbi::Cluster::HandleReleasedCallback& callback,
        mqbnet::ClusterNode*                         upstreamNode);

    bool subtractCounters(
        QueueLiveState*                            qinfo,
        const bmqp_ctrlmsg::QueueHandleParameters& handleParameters,
        StreamsMap::iterator&                      itSubStream);

    /// Method invoked when there is a change of leader or primary or self
    /// status, in order to restore any state for the specified
    /// `partitionId` (i.e., resume the requests that were issued, reissue
    /// open queues to the new in charge nodes).  Note that if `partitionId`
    /// is equal to `mqbi::Storage::k_ANY_PARTITION_ID`, an attempt is
    /// made to restore state for all partitions.
    ///
    /// THREAD: This method is called from the Cluster's dispatcher thread.
    void restoreState(int partitionId);

    void restoreStateRemote();

    void restoreStateCluster(int partitionId);

    /// As the active leader, reconcile every assigned queue's cluster-state
    /// App set against its domain config, repairing drift that no live
    /// `onDomainReconfigured` covered (an App changed while stopped, or while
    /// there was no active leader).  Loads each domain asynchronously.
    ///
    /// THREAD: This method is called from the Cluster's dispatcher thread.
    void reconcileLeaderQueuesAppIds();

    /// Callback for the (asynchronous) domain load kicked off by
    /// `reconcileLeaderQueuesAppIds`; re-dispatches to the cluster dispatcher.
    ///
    /// THREAD: This method can be called from any thread.
    void onReconcileDomain(const bmqp_ctrlmsg::Status& status,
                           mqbi::Domain*               domain);

    /// Reconcile the App set of each assigned queue in the specified `domain`
    /// against its config, issuing a `QueueUpdateAdvisory` per drifting queue.
    ///
    /// THREAD: This method is called from the Cluster's dispatcher thread.
    void reconcileDomainQueuesAppIdsDispatched(mqbi::Domain* domain);

    bmqt::GenericResult::Enum
    restoreStateHelper(QueueContext*        queueContext,
                       mqbnet::ClusterNode* activeNode,
                       const bsl::shared_ptr<PartitionReopenCycle>& cycle);

    void deleteQueue(QueueContext* queueContext);

    void removeQueue(const QueueContextMapIter& it);

    void removeQueueRaw(const QueueContextMapIter& it);

    void checkUnconfirmedV2Dispatched(
        const bsls::TimeInterval&    whenToStop,
        const bsl::function<void()>& completionCallback);

    /// Send StopResponse to the request in the specified 'context.
    void finishStopSequence(StopContext* context);

    /// Send StopResponse to the request in the specified 'context.
    void finishStopSequenceDispatched(StopContext* context);

    void contextHolder(const bsl::shared_ptr<StopContext>& contextSp,
                       const VoidFunctor&                  action);

    /// Send an error response to the specified `destination`.  The specified
    /// `request` contains original request.  The specified `category`, `code
    /// ` and `message` are the details of the response.
    void sendErrorResponse(mqbnet::ClusterNode*                destination,
                           const bmqp_ctrlmsg::ControlMessage& request,
                           bmqp_ctrlmsg::StatusCategory::Value category,
                           int                                 code,
                           const char*                         message);

    bool setStopContext(const mqbnet::ClusterNode*          clusterNode,
                        const bsl::shared_ptr<StopContext>& contextSp);

    void convertToLocal(const QueueContextSp& queueContext,
                        mqbi::Domain*         domain);

    bsl::shared_ptr<PartitionReopenCycle>
    startPartitionReopen(int partitionId, bsls::Types::Uint64 generationCount);

    void completePartitionReopen(PartitionReopenCycle* cycle);

    // PRIVATE ACCESSORS

    /// Return true if for the specified `partitionId`, there is currently a
    /// primary, *and* the primary is active, *and* the primary node is
    /// AVAILABLE, *and* it is different from the optionally specified
    /// `otherThan`, false otherwise.  Note that self node could be an
    /// active primary as well.  The behavior is undefined unless
    /// `partitionId >= 0` and `partitionId < partitionsCount`.
    bool hasActiveAvailablePrimary(int                  partitionId,
                                   mqbnet::ClusterNode* otherThan = 0) const;

    /// Return the current elector term.
    bsls::Types::Uint64 electorTerm() const;

    /// Return true if the queue in the specified `queueContext` is
    /// assigned.
    bool isQueueAssigned(const QueueContext& queueContext) const;

    /// Return true if `requestQueueUnassignment` sent a request for the queue
    /// in the specified `queueContext` under the leaseId the partition still
    /// has.
    bool hasPendingUnassignmentRequest(const QueueContext& queueContext) const;

    /// Return true if the queue in the specified `queueContext` is assigned
    /// and its associated primary is AVAILABLE and is different from the
    /// optionally specified `otherThan`.
    bool isQueuePrimaryAvailable(const QueueContext&  queueContext,
                                 mqbnet::ClusterNode* otherThan = 0) const;

    /// Return true if the self node status is AVAILABLE.
    bool isSelfAvailable() const;

    /// Return true if self is primary for the specified `partitionId` *and*
    /// the self node status is AVAILABLE.
    bool isSelfAvailablePrimary(int partitionId) const;

    void loadUpstreamAndGenCount(mqbnet::ClusterNode** upstreamNode,
                                 bsls::Types::Uint64*  genCount,
                                 int                   partitionId) const;

    /// Compare the specified `state` and `domainConfig` and populate the
    //// specified `added` and `removed` with missing/extra Apps.
    void match(bsl::vector<bsl::string>*          added,
               bsl::vector<bsl::string>*          removed,
               const mqbc::ClusterStateQueueInfo& state,
               const mqbconfm::QueueMode&         domainConfig) const;

    bsls::Types::Uint64 currentGenCount(int pid) const;

    /// Respond to all pending OpenQueue requests with the specified
    /// `status`.
    void finishAllOpening(const QueueContextSp&       queueContext,
                          const bmqp_ctrlmsg::Status& status);

    void finishOpening(
        const OpenQueueContextSp&                  openQueueContext_sp,
        const bmqp_ctrlmsg::Status&                status,
        mqbi::QueueHandle*                         queueHandle,
        const bmqp_ctrlmsg::OpenQueueResponse&     openQueueResponse,
        const mqbi::OpenQueueConfirmationCookieSp& confirmationCookie);

    void setStreamState(const QueueContextSp& queueContextSp,
                        SubQueueContext::Enum state);

    void setStreamState(SubQueueContext*      subQueueContext,
                        SubQueueContext::Enum state);

    // PRIVATE MANIPULATORS
    //   (virtual: mqbc::ClusterMembershipObserver)

    /// Callback invoked when self node's status changes to the specified
    /// `value`.
    void onSelfNodeStatus(bmqp_ctrlmsg::NodeStatus::Value value)
        BSLS_KEYWORD_OVERRIDE;

    // PRIVATE MANIPULATORS
    //   (virtual: mqbc::ElectorInfoObserver)

    /// Callback invoked when the cluster's leader changes to the specified
    /// `node` with the specified `status`.  Note that null is a valid value
    /// for the `node`, and it implies that the cluster has transitioned to
    /// a state of no leader, and in this case, `status` will be
    /// `UNDEFINED`.
    void onClusterLeader(mqbnet::ClusterNode*                node,
                         mqbc::ElectorInfoLeaderStatus::Enum status)
        BSLS_KEYWORD_OVERRIDE;

    // PRIVATE MANIPULATORS
    //   (virtual: mqbc::ClusterStateObserver)

    /// Callback invoked when a queue with the specified `info` gets
    /// assigned to the cluster.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    onQueueAssigned(const bsl::shared_ptr<mqbc::ClusterStateQueueInfo>& info)
        BSLS_KEYWORD_OVERRIDE;

    /// Callback invoked when a queue with the specified `info` gets
    /// unassigned from the cluster.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    onQueueUnassigned(const bsl::shared_ptr<mqbc::ClusterStateQueueInfo>& info)
        BSLS_KEYWORD_OVERRIDE;

    /// Callback invoked when a queue with the specified `uri` belonging to
    /// the specified `domain` is updated with the optionally specified
    /// `addedAppIds` and `removedAppIds`.  If the specified `uri` is empty,
    /// the appId updates are applied to the entire `domain` instead.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onQueueUpdated(const bmqt::Uri&   uri,
                        const bsl::string& domain,
                        const AppInfos&    addedAppIds,
                        const AppInfos&    removedAppIds = AppInfos())
        BSLS_KEYWORD_OVERRIDE;

  private:
    // NOT IMPLEMENTED

    /// Copy constructor and assignment operator are not implemented.
    ClusterQueueHelper(const ClusterQueueHelper&);             // = delete;
    ClusterQueueHelper& operator=(const ClusterQueueHelper&);  // = delete;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(ClusterQueueHelper,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create a new object associated to the specified `clusterData` and
    /// `clusterState`, and using the specified `clusterStateManager` and
    /// `allocator`.
    ClusterQueueHelper(mqbc::ClusterData*         clusterData,
                       mqbc::ClusterState*        clusterState,
                       mqbi::ClusterStateUpdater* clusterStateManager,
                       bslma::Allocator*          allocator);

    /// Destructor
    ~ClusterQueueHelper() BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS

    /// Initialize this object.
    void initialize();

    /// Paired operation of the `initialize()`, undo any action that was
    /// performed during `initialize` and restore that object to a default
    /// constructed state.
    void teardown();

    /// Re-attempt any `createQueue` call parked (see
    /// `QueueLiveState::StoragePendingContext`) on the queue having the
    /// specified `uri` and assigned to the specified `partitionId`, because
    /// its local storage/app was not yet ready.  A no-op if there is no such
    /// queue, no parked context for the queue, or no ACTIVE primary.
    ///
    /// THREAD: This method is invoked in the associated cluster's dispatcher
    ///         thread.
    void onStorageReady(int partitionId, const bmqt::Uri& uri);

    /// Initiate the open queue sequence for the queue having the specified
    /// `uri`, on the specified `domain` and using the specified
    /// `parameters`.  Use the information in the specified `clientContext`
    /// to identify the source of the request, and invoke the specified
    /// `callback` when done (whether success or failure).
    void openQueue(const bmqt::Uri&                           uri,
                   mqbi::Domain*                              domain,
                   const bmqp_ctrlmsg::QueueHandleParameters& handleParameters,
                   const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>&
                                                           clientContext,
                   const mqbi::Cluster::OpenQueueCallback& callback);

    void configureQueue(
        mqbi::Queue*                                       queue,
        const bmqp_ctrlmsg::StreamParameters&              streamParameters,
        unsigned int                                       upstreamSubQueueId,
        const mqbi::QueueHandle::HandleConfiguredCallback& callback);

    void
    closeQueue(mqbi::Queue*                                 queue,
               const bmqp_ctrlmsg::QueueHandleParameters&   handleParameters,
               unsigned int                                 upstreamSubQueueId,
               const mqbi::Cluster::HandleReleasedCallback& callback);

    /// Set the upstream view of the subStream of the specified `queue`
    /// described by the specified `handleParameters` to those parameters,
    /// this node having stopped being the primary for `queue`.
    void onConversionToRemote(
        mqbi::Queue*                               queue,
        const bmqp_ctrlmsg::QueueHandleParameters& handleParameters);

    /// Release every handle a cluster peer opened on a queue of the specified
    /// `partitionId`, self no longer being its primary.  Those peers reopen
    /// against the new primary themselves, so what they relayed here and were
    /// not acked for is theirs to re-send.
    void dropPeerHandles(int partitionId);

    /// Cancel every open and reopen queue request self sent to the primary of
    /// the specified `partitionId`, the primary having changed.  Each
    /// canceled open request is retried against the new primary;
    /// `restoreState` sends a new reopen request.  This is to avoid taking a
    /// response from the old primary.  Raft only.
    void cancelOpenRequests(int partitionId);

    void onQueueHandleCreated(mqbi::Queue*     queue,
                              const bmqt::Uri& uri,
                              bool             handleCreated);

    void onQueueHandleDestroyed(mqbi::Queue* queue, const bmqt::Uri& uri);

    // Only used by Cluster
    // - - - - - - - - - -

    /// Set the cluster state updater to the specified `value` and return a
    /// reference offering modifiable access to this object.
    ClusterQueueHelper&
    setClusterStateUpdater(mqbi::ClusterStateUpdater* value);

    /// Set the storage provider to the specified `value` and return a
    /// reference offering modifiable access to this object.
    ClusterQueueHelper& setStorageManager(mqbi::StorageProvider* value);

    /// Process the open queue in the specified `request` received from the
    /// specified `requester`.
    void
    processPeerOpenQueueRequest(const bmqp_ctrlmsg::ControlMessage& request,
                                mqbc::ClusterNodeSession*           requester);

    /// Process the configure queue stream request in the specified
    /// `request` received from the specified `requester`.
    void processPeerConfigureStreamRequest(
        const bmqp_ctrlmsg::ControlMessage& request,
        mqbc::ClusterNodeSession*           requester);

    /// Process the close queue in the specified `request` received from the
    /// specified `requester`.
    void
    processPeerCloseQueueRequest(const bmqp_ctrlmsg::ControlMessage& request,
                                 mqbc::ClusterNodeSession* requester);

    /// Process, on the leader, the queueUnassignment `request` from the
    /// specified `requester` (a primary asking this leader to GC a queue whose
    /// primary is not the leader): broadcast a QueueUnAssignmentAdvisory for
    /// the requested queue.  Mode-agnostic (legacy/FSM/Raft).
    void processQueueUnassignmentRequest(
        const bmqp_ctrlmsg::ControlMessage& request,
        mqbnet::ClusterNode*                requester);

    /// Delete and unregister all queues which have no clients.
    void processShutdownEvent();

    /// Set the state of the queues to "stopping".
    /// This is a one-way step before shutting down the broker.
    /// In this state, the queues will:
    /// - Continue receiving CONFIRMs, receiving and sending PUTs and ACKs.
    /// - Stop sending PUSHes and stop idle GC.
    void requestToStopQueues();

    void checkUnconfirmedV2(const bsls::TimeInterval&    whenToStop,
                            const bsl::function<void()>& completionCallback);

    /// Garbage-collect all queues which meet the criteria, and have
    /// expired.  If the optionally specified `immediate` flag is true,
    /// delete the qualified queues immediately instead of marking them for
    /// deletion in future. Returns 0 on success or a non-zero error code on
    /// failure.
    int gcExpiredQueues(bool               immediate  = false,
                        const bsl::string& domainName = "");

    bool hasActiveQueue(const bsl::string& domainName);

    /// Start executing multi-step processing of StopRequest or CLOSING node
    /// advisory received from the specified `clusterNode`.   In the case of
    /// StopRequest the specified `request` references the request; in the
    /// advisory case, it is 0.
    /// The steps for each queue are:
    ///  1. De-configure the queue to stop upstream PUSHing.
    ///  2. Wait the configured `stopTimeoutMs` is there are any pending
    ///     PUSH messages to collect CONFIRMs.
    ///  3. Close the queue.
    ///  4. Send StopResponse.
    /// The optionally specified `partitions` filters which queues will be
    /// de-configured and closed.  Invoke the optionally specified 'callback
    /// upon completion of (asynchronous) processing of all queues.
    /// Return counted reference to the `StopContext` which deleter sends
    /// StopResponse and invokes the callback.
    bsl::shared_ptr<StopContext> processNodeStoppingNotification(
        mqbnet::ClusterNode*                clusterNode,
        const bmqp_ctrlmsg::ControlMessage* request,
        mqbc::ClusterNodeSession*           ns,
        const VoidFunctor&                  callback = VoidFunctor());

    /// Called upon leader becoming available.
    void onLeaderAvailable();

    /// Called (Raft mode only) upon any peer node becoming available.  A
    /// peer becoming available may be the primary of a partition for which
    /// self has buffered open-queue requests that were waiting on that
    /// primary node's availability, so re-drive queue state restore to
    /// process them.
    void onNodeAvailable();

    /// Invoked when the upstream connection (primary node in replica mode,
    /// active node in proxy) for the specified `partitionId` has changed
    /// availability.  Notify all affected queues.  A null `node` means the
    /// upstream is gone: those queues buffer instead of relaying, and their
    /// next restore reopens rather than assuming the handles upstream
    /// survived.
    void onUpstreamNodeChange(mqbnet::ClusterNode* node, int partitionId);

    /// Invoked after the specified `partitionId` gets assigned to the
    /// specified `primary` with the specified `status`.  Note that null is
    /// a valid value for the `primary`, and it implies that there is no
    /// primary for that partition.  Also note that this method will be
    /// invoked when the `primary` or the `status` or both change.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    afterPartitionPrimaryAssignment(int                  partitionId,
                                    mqbnet::ClusterNode* primary,
                                    bmqp_ctrlmsg::PrimaryStatus::Value status);

    // ACCESSORS

    /// Return the queue having the specified `id`, or a null pointer if no
    /// such queue is found.
    mqbi::Queue* lookupQueue(int id) const;

    /// Load to the specified `out` object information about all queues that
    /// are currently known in the cluster and their associated metadata.
    void loadQueuesInfo(mqbcmd::StorageContent* out) const;

    /// Return true if this object is in the process of restoring its
    /// state; that is reopening the queues which were previously opened
    /// before a failover (active node switch, primary switch, ...).
    bool isFailoverInProgress() const;

    /// Return the number of currently pending reopen-queue requests.
    int numPendingReopenQueueRequests() const;

    /// Dump the internal state of this object to the specified
    /// `clusterQueueHelper` object.
    void loadState(mqbcmd::ClusterQueueHelper* clusterQueueHelper) const;

    /// Return `true` if this node is shutting down using new shutdown logic.
    /// This can only be true when all cluster nodes support StopRequest V2.
    bool isShutdownLogicOn() const;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// -------------------------------------
// class ClusterQueueHelper::StopContext
// -------------------------------------

inline ClusterQueueHelper::StopContext::StopContext(
    mqbnet::ClusterNode* source,
    const VoidFunctor&   callback,
    bslma::Allocator*    allocator)
: d_peer(source)
, d_response(allocator)
, d_callback(callback)
, d_previous_sp()
{
}

// -----------------------------------------
// struct ClusterQueueHelper::QueueLiveState
// -----------------------------------------

inline bool ClusterQueueHelper::QueueLiveState::isIdle() const
{
    return d_numQueueHandles == 0 && d_numHandleCreationsInProgress == 0 &&
           d_inFlight == 0;
}

// ---------------------------------------
// struct ClusterQueueHelper::QueueContext
// ---------------------------------------

inline ClusterQueueHelper::QueueContext::QueueContext(
    const bmqt::Uri&  uri,
    bslma::Allocator* allocator)
: d_liveQInfo(allocator)
, d_stateQInfo_sp(0)
, d_uri(uri, allocator)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(uri.asString() == uri.canonical() &&
                     "'uri' must be the canonical URI");
}

// ACCESSORS
inline const bmqt::Uri& ClusterQueueHelper::QueueContext::uri() const
{
    return d_uri;
}

inline const mqbu::StorageKey& ClusterQueueHelper::QueueContext::key() const
{
    return d_stateQInfo_sp ? d_stateQInfo_sp->key()
                           : mqbu::StorageKey::k_NULL_KEY;
}

inline int ClusterQueueHelper::QueueContext::partitionId() const
{
    return d_stateQInfo_sp ? d_stateQInfo_sp->partitionId()
                           : mqbi::Storage::k_INVALID_PARTITION_ID;
}

// ----------------------------------------------
// class ClusterQueueHelper::PartitionReopenCycle
// ----------------------------------------------

inline ClusterQueueHelper::PartitionReopenCycle::PartitionReopenCycle(
    ClusterQueueHelper* owner,
    bsls::Types::Uint64 generationCount,
    int                 partitionId)
: d_owner_p(owner)
, d_generationCount(generationCount)
, d_partitionId(partitionId)
, d_isSuccess(true)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_owner_p);
}

inline ClusterQueueHelper::PartitionReopenCycle::~PartitionReopenCycle()
{
    d_owner_p->completePartitionReopen(this);
};

inline void ClusterQueueHelper::PartitionReopenCycle::setAsFailed()
{
    d_isSuccess = false;
}

inline bsls::Types::Uint64
ClusterQueueHelper::PartitionReopenCycle::generationCount() const
{
    return d_generationCount;
}

inline int ClusterQueueHelper::PartitionReopenCycle::partitionId() const
{
    return d_partitionId;
}

inline bool ClusterQueueHelper::PartitionReopenCycle::isSuccess() const
{
    return d_isSuccess;
}

// ------------------------
// class ClusterQueueHelper
// ------------------------

inline bsl::shared_ptr<ClusterQueueHelper::PartitionReopenCycle>
ClusterQueueHelper::startPartitionReopen(int                 partitionId,
                                         bsls::Types::Uint64 generationCount)
{
    bsl::shared_ptr<PartitionReopenCycle> cycle =
        d_reopenCycles[partitionId].lock();

    if (cycle) {
        if (generationCount == cycle->generationCount()) {
            return cycle;  // RETURN
        }
        cycle->setAsFailed();
        // this cycle does not count anymore; we will start a new one
    }

    // Start new restore cycle
    cycle = bsl::allocate_shared<PartitionReopenCycle>(d_allocator_p,
                                                       this,
                                                       generationCount,
                                                       partitionId);
    d_reopenCycles[partitionId] = cycle;

    return cycle;
}

inline void
ClusterQueueHelper::completePartitionReopen(PartitionReopenCycle* cycle)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(cycle);

    int pid = cycle->partitionId();

    if (cycle->isSuccess()) {
        d_reopenCycles.erase(pid);
        if (d_reopenCycles.empty()) {
            BALL_LOG_INFO << d_cluster_p->description() << ": state restored";
        }
    }
    else {
        // Keep the entry (weak_ptr) as an indication of unhealthy partition.
        // Next 'restoreState' call will retry and replace the entry.
        BALL_LOG_INFO << d_cluster_p->description() << ": partition [" << pid
                      << "] has failed to reopen";
    }
}

inline bool ClusterQueueHelper::hasActiveAvailablePrimary(
    int                  partitionId,
    mqbnet::ClusterNode* otherThan) const
{
    const ClusterStatePartitionInfo& pinfo = d_clusterState_p->partition(
        partitionId);

    if (0 == pinfo.primaryNode() || otherThan == pinfo.primaryNode()) {
        return false;  // RETURN
    }

    if (bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE != pinfo.primaryStatus()) {
        return false;  // RETURN
    }

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(
            pinfo.primaryNode());
    BSLS_ASSERT_SAFE(ns);

    return bmqp_ctrlmsg::NodeStatus::E_AVAILABLE == ns->nodeStatus();
}

inline bsls::Types::Uint64 ClusterQueueHelper::electorTerm() const
{
    return d_clusterData_p->electorInfo().electorTerm();
}

inline bool
ClusterQueueHelper::isQueueAssigned(const QueueContext& queueContext) const
{
    if (d_cluster_p->isRemote()) {
        return queueContext.d_liveQInfo.d_id !=
               bmqp::QueueId::k_UNASSIGNED_QUEUE_ID;  // RETURN
    }

    const mqbc::ClusterStateQueueInfo* qinfo =
        queueContext.d_stateQInfo_sp.get();

    if (qinfo == 0 ||
        qinfo->state() != mqbc::ClusterStateQueueInfo::State::k_ASSIGNED) {
        return false;  // RETURN
    }

    // The active leader withholds a queue whose unassignment it has in flight
    // this term: serving it would write under a queueKey the advisory is about
    // to remove.
    if (d_clusterData_p->electorInfo().isSelfActiveLeader() &&
        qinfo->isUnassigning(electorTerm())) {
        return false;  // RETURN
    }

    BSLS_ASSERT_SAFE(qinfo->partitionId() !=
                         mqbi::Storage::k_INVALID_PARTITION_ID &&
                     !qinfo->key().isNull());
    return true;
}

inline bool ClusterQueueHelper::hasPendingUnassignmentRequest(
    const QueueContext& queueContext) const
{
    const unsigned int leaseId =
        queueContext.d_liveQInfo.d_unassignmentRequestLeaseId;

    // A request sent under a leaseId the partition has moved past cannot
    // commit: the leader refuses it with 'e_SOURCE_NOT_PRIMARY'.
    return leaseId != 0 &&
           leaseId == d_clusterState_p->partition(queueContext.partitionId())
                          .primaryLeaseId();
}

inline bool ClusterQueueHelper::isQueuePrimaryAvailable(
    const QueueContext&  queueContext,
    mqbnet::ClusterNode* otherThan) const
{
    if (d_cluster_p->isRemote()) {
        // For a remote cluster, the queue's primary is available if the queue
        // is assigned and the cluster has a leader (in this situation, the
        // leader is the active node of the proxy cluster).
        return queueContext.d_liveQInfo.d_id !=
                   bmqp::QueueId::k_UNASSIGNED_QUEUE_ID &&
               d_clusterData_p->electorInfo().leaderNode() != 0 &&
               d_clusterData_p->electorInfo().leaderNode() != otherThan &&
               d_clusterData_p->electorInfo().electorState() ==
                   mqbnet::ElectorState::e_LEADER;

        // RETURN
    }

    // For a cluster member, a queue's primary is available if queue is
    // assigned to a valid partition, that partition has a primary, and the
    // primary is active.  A queue awaiting unassignment keeps the partition
    // it was assigned to, so the partition alone does not say it is assigned.

    return isQueueAssigned(queueContext) &&
           hasActiveAvailablePrimary(queueContext.partitionId(), otherThan);
}

inline bool ClusterQueueHelper::isSelfAvailable() const
{
    return bmqp_ctrlmsg::NodeStatus::E_AVAILABLE ==
           d_clusterData_p->membership().selfNodeStatus();
}

inline bool ClusterQueueHelper::isSelfAvailablePrimary(int partitionId) const
{
    if (!d_clusterState_p->isSelfPrimary(partitionId)) {
        return false;  // RETURN
    }

    if (d_cluster_p->isFSMWorkflow()) {
        return true;  // RETURN
    }

    return isSelfAvailable();
}

inline void
ClusterQueueHelper::loadUpstreamAndGenCount(mqbnet::ClusterNode** upstreamNode,
                                            bsls::Types::Uint64*  genCount,
                                            int partitionId) const
{
    if (d_cluster_p->isRemote()) {
        *upstreamNode = d_clusterData_p->electorInfo().leaderNode();
        *genCount     = d_clusterData_p->electorInfo().electorTerm();
    }
    else {
        const ClusterStatePartitionInfo& pinfo = d_clusterState_p->partition(
            partitionId);
        *upstreamNode = pinfo.primaryNode();
        *genCount     = pinfo.primaryLeaseId();
    }
}

inline ClusterQueueHelper&
ClusterQueueHelper::setStorageManager(mqbi::StorageProvider* value)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(!value || !d_storageManager_p);
    // Prevent setting it twice, but allow to unset.

    d_storageManager_p = value;
    return *this;
}

inline ClusterQueueHelper&
ClusterQueueHelper::setClusterStateUpdater(mqbi::ClusterStateUpdater* value)
{
    d_clusterStateManager_p = value;
    return *this;
}

inline mqbi::Queue* ClusterQueueHelper::lookupQueue(int id) const
{
    QueueContextByIdMap::const_iterator it = d_queuesById.find(id);
    return (it == d_queuesById.end()
                ? 0
                : it->second->d_liveQInfo.d_queue_sp.get());
}

inline bool ClusterQueueHelper::isFailoverInProgress() const
{
    return !d_reopenCycles.empty();
}

inline bool ClusterQueueHelper::isShutdownLogicOn() const
{
    return d_isShutdownLogicOn;
}

inline bsls::Types::Uint64 ClusterQueueHelper::currentGenCount(int pid) const
{
    if (d_cluster_p->isRemote()) {
        return d_clusterData_p->electorInfo().electorTerm();
    }
    else {
        return d_clusterState_p->partition(pid).primaryLeaseId();
    }
}

}  // close package namespace
}  // close enterprise namespace

#endif
