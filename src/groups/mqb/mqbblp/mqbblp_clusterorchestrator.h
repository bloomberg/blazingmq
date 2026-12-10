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

#ifndef INCLUDED_MQBBLP_CLUSTERORCHESTRATOR
#define INCLUDED_MQBBLP_CLUSTERORCHESTRATOR

/// @file mqbblp_clusterorchestrator.h
///
/// @brief Provide a mechanism to orchestrate the state and health of cluster.
///
/// @bbref{mqbblp::ClusterOrchestrator} is a mechanism to orchestrate the
/// state and health of a cluster.
///
/// Thread Safety                          {#mqbblp_clusterorchestrator_thread}
/// =============

/// The @bbref{mqbblp::ClusterOrchestrator} object is not thread safe and
/// should always be manipulated from the associated cluster's dispatcher
/// thread, unless explicitly documented in a method's contract.

// MQB
#include <mqbblp_clusterqueuehelper.h>
#include <mqbc_clusterdata.h>
#include <mqbc_clusternodesession.h>
#include <mqbc_clusterstate.h>
#include <mqbcfg_messages.h>
#include <mqbconfm_messages.h>
#include <mqbi_clusterstatemanager.h>
#include <mqbi_dispatcher.h>
#include <mqbnet_elector.h>
#include <mqbraft_clusterstateraft.h>
#include <mqbraft_partitionraftmanager.h>

// BMQ
#include <bmqma_countingallocatorstore.h>
#include <bmqp_ctrlmsg_messages.h>
#include <bmqp_event.h>
#include <bmqu_managedcallback.h>

// BDE
#include <ball_log.h>
#include <bdld_manageddatum.h>
#include <bdlmt_eventscheduler.h>
#include <bsl_iostream.h>
#include <bsl_memory.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bslma_managedptr.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_keyword.h>
#include <bsls_types.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace mqbc {
class ClusterState;
}
namespace mqbcmd {
class ClusterStateCommand;
}
namespace mqbcmd {
class ClusterResult;
}
namespace mqbi {
class StorageManager;
}
namespace mqbnet {
class ClusterNode;
}

namespace mqbblp {

// =========================
// class ClusterOrchestrator
// =========================

// @todo Document
class ClusterOrchestrator {
  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBBLP.CLUSTERORCHESTRATOR");

  private:
    // PRIVATE TYPES
    typedef bslma::ManagedPtr<mqbnet::Elector> ElectorMp;

    typedef bslma::ManagedPtr<mqbi::ClusterStateManager> ClusterStateManagerMp;

    typedef mqbc::ClusterMembership::ClusterNodeSessionMapIter
        ClusterNodeSessionMapIter;

    typedef bslma::ManagedPtr<bdld::ManagedDatum> ManagedDatumMp;

    typedef mqbc::ClusterNodeSession::QueueHandleMap QueueHandleMap;

    typedef mqbc::ClusterNodeSession::QueueHandleMapIter QueueHandleMapIter;

    typedef mqbc::ClusterNodeSession::QueueHandleMapConstIter
        QueueHandleMapConstIter;

    typedef bdlmt::EventScheduler::RecurringEventHandle RecurringEventHandle;

    typedef mqbc::ClusterStateQueueInfo::AppInfos AppInfos;

    /// The purpose is to avoid memory allocation by bdlf::BindUtil::bind
    /// when dispatching ElectorEvent from IO to Cluster.
    class OnElectorEventFunctor
    : public bmqu::ManagedCallback::CallbackFunctor {
      private:
        // PRIVATE DATA
        ClusterOrchestrator* d_orchestrator_p;
        const bmqp::Event    d_event;
        mqbnet::ClusterNode* d_source_p;

      public:
        // CREATORS
        explicit OnElectorEventFunctor(ClusterOrchestrator* orchestrator,
                                       const bmqp::Event&   event,
                                       mqbnet::ClusterNode* source_p);

        ~OnElectorEventFunctor() BSLS_KEYWORD_OVERRIDE;

        void operator()() const BSLS_KEYWORD_OVERRIDE;
    };

    /// Vector of pairs of buffered primary status advisories and their source
    typedef bsl::vector<
        bsl::pair<bmqp_ctrlmsg::PrimaryStatusAdvisory, mqbnet::ClusterNode*> >
        PrimaryStatusAdvisoryInfos;
    typedef PrimaryStatusAdvisoryInfos::const_iterator
        PrimaryStatusAdvisoryInfosCIter;

    typedef bsl::vector<PrimaryStatusAdvisoryInfos>
        PrimaryStatusAdvisoryInfosVec;

  private:
    // DATA

    /// Allocator to use.
    bslma::Allocator* d_allocator_p;

    /// Allocator store to spawn new allocators for sub-components.
    bmqma::CountingAllocatorStore d_allocators;

    bool d_isStarted;

    /// Whether an available advisory was sent to peer nodes.  Per the contract
    /// of node startup sequence, we will only emit this advisory *once* in the
    /// lifetime of this instance.
    bool d_wasAvailableAdvisorySent;

    /// Cluster configuration to use.
    mqbcfg::ClusterDefinition& d_clusterConfig;

    mqbi::Cluster* d_cluster_p;

    /// Transient cluster data.
    mqbc::ClusterData* d_clusterData_p;

    /// Cluster's state manager.
    ClusterStateManagerMp d_stateManager_mp;

    /// Cluster's queue helper.
    ClusterQueueHelper d_queueHelper;

    ElectorMp d_elector_mp;

    bslma::ManagedPtr<mqbraft::ClusterStateRaft> d_clusterStateRaft_mp;

    bslma::ManagedPtr<mqbraft::PartitionRaftManager> d_partitionRaftManager_mp;

    /// Cluster state.  Held directly (not via `d_stateManager_mp`, which is
    /// null in Raft mode) so the Raft leadership path can update partition
    /// primary state.  Set in `init()`.
    mqbc::ClusterState* d_clusterState_p;

    mqbi::StorageManager* d_storageManager_p;

    RecurringEventHandle d_consumptionMonitorEventHandle;

    /// Vector, indexed by partitionId, of vectors of pairs of buffered primary
    /// status advisories and their source.
    PrimaryStatusAdvisoryInfosVec d_bufferedPrimaryStatusAdvisoryInfosVec;

    /// Recurring `onAvailabilityTick`.  Raft mode only.
    RecurringEventHandle d_availabilityTickHandle;

  private:
    // NOT IMPLEMENTED
    ClusterOrchestrator(const ClusterOrchestrator&);             // = delete;
    ClusterOrchestrator& operator=(const ClusterOrchestrator&);  // = delete;

  private:
    // PRIVATE MANIPULATORS

    /// Initialize data members for the given cluster mode
    void init(mqbc::ClusterState* clusterState);

    /// Return the dispatcher of the associated cluster.
    mqbi::Dispatcher* dispatcher();

    /// Return the availability decisions held by the cluster state
    /// (`ClusterState::availability`).  Raft mode only.
    mqbc::ClusterAvailability& availability();

    void processRaftClusterEventDispatched(
        const bsl::shared_ptr<const bdlbb::Blob>& blob,
        mqbnet::ClusterNode*                      source);

    void processRaftCslSnapshotDispatched(
        const bsl::shared_ptr<const bdlbb::Blob>& blob,
        mqbnet::ClusterNode*                      source);

    void processElectorEventDispatched(const bmqp::Event&   event,
                                       mqbnet::ClusterNode* source);

    /// Callback provided to the elector instance for notification in change
    /// of elector to the specified `state` having specified `term`, and
    /// having the specified `leaderNodeId`, with the reason for state
    /// change captured in the specified `code`.  Note that `leaderNodeId`
    /// could be invalid which indicates absence of a leader.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onElectorStateChange(mqbnet::ElectorState::Enum            state,
                              mqbnet::ElectorTransitionReason::Enum code,
                              int                 leaderNodeId,
                              bsls::Types::Uint64 term);

    void electorTransitionToDormant(int                 leaderNodeId,
                                    bsls::Types::Uint64 term);
    void electorTransitionToFollower(int                 leaderNodeId,
                                     bsls::Types::Uint64 term);
    void electorTransitionToCandidate(int                 leaderNodeId,
                                      bsls::Types::Uint64 term);

    /// Helper routine invoked to handle transition to the corresponding
    /// elector state with the specified `leaderNodeId` having the specified
    /// `term`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void electorTransitionToLeader(int leaderNodeId, bsls::Types::Uint64 term);

    /// Executed by any thread.
    void onPartitionPrimaryStatusDispatched(int          partitionId,
                                            int          status,
                                            unsigned int primaryLeaseId);

    /// If self is still the primary of the specified `partitionId` with the
    /// specified `primaryLeaseId`, and the active leader, assign self this
    /// partition again with a leaseId above the specified `writeHeadLeaseId`.
    /// If self is not the active leader, stop the node.  Legacy only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    onPrimaryLeaseIdBelowWriteHeadDispatched(int          partitionId,
                                             unsigned int primaryLeaseId,
                                             unsigned int writeHeadLeaseId);

    /// Apply a Raft leadership change for the specified `partitionId`: record
    /// the specified `leaderNodeId` (or `RaftNode::k_INVALID_NODE_ID` for no
    /// leader) as the partition primary with the specified `term` as its lease
    /// id, and open (E_ACTIVE) or close (E_PASSIVE) the partition gate in
    /// `ClusterState` accordingly.  Raft-mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onPartitionRaftLeadershipDispatched(int                 partitionId,
                                             int                 leaderNodeId,
                                             bsls::Types::Uint64 term,
                                             bool                haveCommit);

    /// Signal that self has converted its queues of the specified
    /// `partitionId` to remote, as asked at the specified `leaseId`.
    ///
    /// THREAD: Executed by the partition dispatcher thread.
    void onQueuesConvertedToRemote(int partitionId, unsigned int leaseId);

    /// Record in `ClusterState::availability` that self has converted its
    /// queues of the specified `partitionId` to remote, as asked at the
    /// specified `leaseId`, and perform the resulting action.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onQueuesConvertedToRemoteDispatched(int          partitionId,
                                             unsigned int leaseId);

    /// Act on a CSL event with the specified `leaderId` as the CSL leader at
    /// the specified `term`; the specified `haveCommit` tells whether a
    /// `LeaderAdvisory` of `term` was applied:
    ///
    /// 1. record the CSL leader and term, and the `LeaderAdvisory`, in
    ///    `ClusterState::availability`;
    /// 2. if the CSL state is caught up, mark the CSL leader `e_ACTIVE` in
    ///    `ElectorInfo`;
    /// 3. evaluate every partition (`mqbc::ClusterAvailability::evaluate`).
    ///
    /// Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onClusterRaftLeadershipDispatched(int                 leaderId,
                                           bsls::Types::Uint64 term,
                                           bool                haveCommit);

    /// Propose to the CSL one `PartitionPrimaryAdvisory` carrying the
    /// specified `partitions`, unless `partitions` is empty.  Log an error if
    /// the proposal fails.  Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void proposeLeaseIds(
        const bsl::vector<bmqp_ctrlmsg::PartitionPrimaryInfo>& partitions);

    /// Call `onAvailabilityTickDispatched` on the cluster dispatcher thread.
    /// Raft mode only.
    ///
    /// THREAD: This method is invoked in the scheduler's thread.
    void onAvailabilityTick();

    /// Call `mqbc::ClusterAvailability::tick`, unless self is stopping.
    /// Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onAvailabilityTickDispatched();

    /// Transfer partition Raft leadership of the specified `partitionId` to
    /// the first available node after self in the cluster's node list.  Do
    /// nothing if there is none.  Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void transferPartitionLeadership(int partitionId);

    /// Activate the specified `partitionId`: if self is the primary, conform
    /// the partition to the cluster state
    /// (`PartitionRaftManager::conformToClusterState`), then mark the
    /// partition `E_ACTIVE`.  Called by `ClusterState::availability`
    /// (`mqbc::ClusterAvailability::ActivateCb`).  Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void activatePartition(int partitionId);

    /// Transition self to `E_AVAILABLE`.  Called by
    /// `ClusterState::availability` the first time every partition is active
    /// (`mqbc::ClusterAvailability::AvailableCb`).  Raft mode only.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onAvailable();

    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void onNodeUnavailable(mqbnet::ClusterNode* node);

    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void dropPeerQueues(mqbc::ClusterNodeSession* ns);

    void timerCb();

    void timerCbDispatched();

    /// THREAD: Executed by the dispatcher thread for the specified
    ///         `partitionId`.
    void onQueueActivityTimer(bsls::Types::Int64 timer, int partitionId);

    /// Process the specified `notification` from the specified `notifier`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processLeaderPassiveNotification(
        const bmqp_ctrlmsg::StateNotification& notification,
        mqbnet::ClusterNode*                   notifier);

    /// Start (asynchronous) processing of StopRequest / CLOSING node
    /// advisory from the specified `ns`.  In the case of StopRequest,
    /// the specified `request` is the StopRequest.  In the advisory case,
    /// the `request` is 0.
    void processNodeStoppingNotification(
        mqbc::ClusterNodeSession*           ns,
        const bmqp_ctrlmsg::ControlMessage* request);

    /// Hand cluster leadership to the node whose host name is the specified
    /// `targetName`, writing the outcome to the specified `result`.  Return 0
    /// if the transfer was initiated and non-zero otherwise; the caller waits
    /// for the target to take over.  Legacy cannot move leadership, so it only
    /// reports whether self is already the leader and is itself the target.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    int processTransferLeadership(mqbcmd::ClusterResult* result,
                                  const bsl::string&     targetName);

    // PRIVATE ACCESSORS

    /// Return true if this is a local cluster.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    bool isLocal() const;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(ClusterOrchestrator,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create an instance with the specified `clusterConfig`, `cluster`,
    /// `clusterData`, `clusterState` and `allocator`.
    ClusterOrchestrator(mqbcfg::ClusterDefinition& clusterConfig,
                        mqbi::Cluster*             cluster,
                        mqbc::ClusterData*         clusterData,
                        mqbc::ClusterState*        clusterState,
                        bslma::Allocator*          allocator);

    /// Destroy this instance.  Behavior is undefined unless this instance
    /// is stopped.
    ~ClusterOrchestrator();

    // MANIPULATORS

    /// Start this instance.  Return 0 in case of success, non-zero value
    /// otherwise.  In case of failure, the specified `errorDescription`
    /// will be populated with a brief error message.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    int start(bsl::ostream& errorDescription);

    /// Stop this instance.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void stop();

    /// Set the storage manager to the specified `value`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void setStorageManager(mqbi::StorageManager* value);

    /// Update the datum statistics for the optionally specified
    /// `nodeSession`, or all nodes if `nodeSession` is 0.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void updateDatumStats(mqbc::ClusterNodeSession* nodeSession = 0);

    /// Transition the cluster to AVAILABLE status, and broadcast a node
    /// status advisory to peers.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void transitionToAvailable();

    /// Process the specified node status `advisory` from the specified
    /// `source` peer node.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processNodeStatusAdvisory(const bmqp_ctrlmsg::ControlMessage& advisory,
                              mqbnet::ClusterNode*                source);

    /// Process the node state change event from the specified `node` peer
    /// node with the specified `isAvailable` flag indicating node's
    /// availability.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processNodeStateChangeEvent(mqbnet::ClusterNode* node,
                                     bool                 isAvailable);

    /// Process the specified elector `event` from the specified `source`.
    /// Behavior is undefined unless `event` is of type `ELECTOR`.
    ///
    /// THREAD: This method is invoked in the associated cluster's IO
    ///         thread.
    void processElectorEvent(const bmqp::Event&   event,
                             mqbnet::ClusterNode* source);

    /// Process an incoming binary Raft AppendEntries event
    /// (e_RAFT_CLUSTER) from the specified 'source'.
    void processRaftClusterEvent(const bmqp::Event&   event,
                                 mqbnet::ClusterNode* source);

    /// Process an incoming binary Raft AppendEntries event
    /// (e_RAFT_PARTITION) from the specified 'source'.  Dispatches to the
    /// partition thread internally.
    void processRaftPartitionEvent(const bmqp::Event&   event,
                                   mqbnet::ClusterNode* source);

    /// Process an incoming Raft snapshot chunk event (e_RAFT_SNAPSHOT) from
    /// the specified 'source'.  Dispatches to the partition thread internally.
    void processRaftSnapshotEvent(const bmqp::Event&   event,
                                  mqbnet::ClusterNode* source);

    /// Process an incoming Raft control message (election, response) from
    /// the specified 'source'.
    void processRaftControlMessage(const bmqp_ctrlmsg::RaftMessage& message,
                                   mqbnet::ClusterNode*             source);

    /// Process the specified leader-sync-state-query `message` from the
    /// specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processLeaderSyncStateQuery(const bmqp_ctrlmsg::ControlMessage& message,
                                mqbnet::ClusterNode*                source);

    /// Process the specified leader-sync-data-query `message` from the
    /// specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processLeaderSyncDataQuery(const bmqp_ctrlmsg::ControlMessage& message,
                               mqbnet::ClusterNode*                source);

    /// Process the specified `event`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processClusterStateEvent(const mqbevt::ClusterStateEvent& event);

    /// Process the queue assignment in the specified `request`, received
    /// from the specified `requester`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processQueueAssignmentRequest(const bmqp_ctrlmsg::ControlMessage& request,
                                  mqbnet::ClusterNode* requester);

    /// Process the queue unassignment in the specified `request`, received
    /// from the specified `requester` (a primary asking this leader to gc a
    /// queue).
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processQueueUnassignmentRequest(
        const bmqp_ctrlmsg::ControlMessage& request,
        mqbnet::ClusterNode*                requester);

    /// Process the specified storage sync request `message` from the
    /// specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processStorageSyncRequest(const bmqp_ctrlmsg::ControlMessage& message,
                                   mqbnet::ClusterNode*                source);

    /// Process the partition sync state request in the specified `message`
    /// from the specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processPartitionSyncStateRequest(
        const bmqp_ctrlmsg::ControlMessage& message,
        mqbnet::ClusterNode*                source);

    /// Process the partition sync data request in the specified `message`
    /// from the specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processPartitionSyncDataRequest(
        const bmqp_ctrlmsg::ControlMessage& message,
        mqbnet::ClusterNode*                source);

    /// Process the partition sync data request status in the specified
    /// `message` from the specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void processPartitionSyncDataRequestStatus(
        const bmqp_ctrlmsg::ControlMessage& message,
        mqbnet::ClusterNode*                source);

    /// Process the primary status advisory in the specified `message` from
    /// the specified `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processPrimaryStatusAdvisory(const bmqp_ctrlmsg::ControlMessage& message,
                                 mqbnet::ClusterNode*                source);
    void processPrimaryStatusAdvisoryImpl(
        const bmqp_ctrlmsg::PrimaryStatusAdvisory& primaryAdv,
        mqbnet::ClusterNode*                       source);

    /// Process the specified `notification` (StateNotification) from the
    /// specified `notifier`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    void
    processStateNotification(const bmqp_ctrlmsg::ControlMessage& notification,
                             mqbnet::ClusterNode*                notifier);

    /// Process the specified `request` as StopRequest received from the
    /// specified `source`.
    void processStopRequest(const bmqp_ctrlmsg::ControlMessage& request,
                            mqbnet::ClusterNode*                source);

    /// Process the specified cluster state FSM `message` from the specified
    /// `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's dispatcher
    ///         thread.
    void
    processClusterStateFSMMessage(const bmqp_ctrlmsg::ControlMessage& message,
                                  mqbnet::ClusterNode*                source);

    /// Process the specified partition FSM `message` from the specified
    /// `source`.
    ///
    /// THREAD: This method is invoked in the associated cluster's dispatcher
    ///         thread.
    void processPartitionMessage(const bmqp_ctrlmsg::ControlMessage& message,
                                 mqbnet::ClusterNode*                source);

    /// Invoked by @bbref{mqbblp::Cluster} when recovery has succeeded.
    ///
    /// @todo this is mostly temporary.
    void onRecoverySuccess();

    /// Invoked to perform validation of IncoreCSL's contents (on disk)
    /// against the "real" cluster state.  Logs a descriptive error message
    /// if inconsistencies are detected.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    /// dispatcher thread.
    ///
    /// @todo This is mostly temporary, used in phase I of integrating
    /// IncoreCSL.
    void validateClusterStateLedger();

    /// Unregister the specified 'removed' and register the specified `added`
    /// for the specified  `domainName`.  Return `0` on success.
    /// Invoked by @bbref{mqbblp::Cluster}.
    mqbi::ClusterErrorCode::Enum updateAppIds(
        const bsl::shared_ptr<const bsl::vector<bsl::string> >& added,
        const bsl::shared_ptr<const bsl::vector<bsl::string> >& removed,
        const bsl::string&                                      domainName);

    /// Register a queue info for the queue with the specified `uri`,
    /// `partitionId`, `queueKey` and `appIdInfos`.  If the specified
    /// `forceUpdate` flag is true, update queue info even if it is valid
    /// but different from the specified `queueKey` and `partitionId`.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    /// TODO_CSL: Legacy only.  Remove.
    void registerQueueInfo(const bmqt::Uri&        uri,
                           int                     partitionId,
                           const mqbu::StorageKey& queueKey,
                           const AppInfos&         appIdInfos,
                           bool                    forceUpdate);

    /// Executed by any thread.
    void onPartitionPrimaryStatus(int          partitionId,
                                  int          status,
                                  unsigned int primaryLeaseId);

    /// Signal that primary sync of the specified `partitionId` pulled records
    /// with the specified `writeHeadLeaseId`, above the specified
    /// `primaryLeaseId` assigned to self.  Wired as
    /// `mqbblp::StorageManager::PrimaryLeaseIdBelowWriteHeadCb`.  Legacy only.
    ///
    /// THREAD: Executed by any thread.
    void onPrimaryLeaseIdBelowWriteHead(int          partitionId,
                                        unsigned int primaryLeaseId,
                                        unsigned int writeHeadLeaseId);

    /// Signal a Raft leadership change for the specified `partitionId`: the
    /// current leader is the specified `leaderNodeId` (or
    /// `RaftNode::k_INVALID_NODE_ID` if none) at the specified `term`.  Wired
    /// as `PartitionRaft`'s leadership callback (Raft-mode only).
    ///
    /// THREAD: Executed by the partition dispatcher thread.
    void onPartitionRaftLeadership(int                 partitionId,
                                   int                 leaderNodeId,
                                   bsls::Types::Uint64 term,
                                   bool                haveCommit);

    /// Signal a CSL event: the CSL leader changed, or a `LeaderAdvisory` of
    /// the current CSL term was applied.  The CSL leader is the specified
    /// `leaderId` (or `RaftNode::k_INVALID_NODE_ID` if none) at the specified
    /// `term`; the specified `haveCommit` tells whether a `LeaderAdvisory` of
    /// `term` was applied.  Wired as `ClusterStateRaft`'s availability
    /// callback (Raft-mode only).
    ///
    /// THREAD: Executed by the cluster dispatcher thread.
    void onClusterRaftLeadership(int                 leaderId,
                                 bsls::Types::Uint64 term,
                                 bool                haveCommit);

    /// Re-check readiness of any queue-open locally parked on the storage/app
    /// for the specified `uri` on the specified `partitionId` becoming
    /// available.  Wired as `Cluster::onQueueStorageReady`'s cluster-thread
    /// continuation (see `mqbi::Cluster::onQueueStorageReady`).
    ///
    /// THREAD: This method is invoked in the associated cluster's dispatcher
    ///         thread (the caller is responsible for the hop).
    void onQueueStorageReady(int partitionId, const bmqt::Uri& uri);

    /// PFSM signals when it is `e_DONE_RECEIVING_DATA_CHUNKS`.  Previously
    /// buffered PrimaryStatusAdvisories should be reread.
    void processBufferedPrimaryStatusAdvisories(int partitionId);

    /// Process the specified `command`, and write the result to the
    /// clusterResult object.  Return 0 if the command was successfully
    /// processed, or a non-zero value otherwise.
    ///
    /// THREAD: This method is invoked in the associated cluster's
    ///         dispatcher thread.
    int processCommand(const mqbcmd::ClusterStateCommand& command,
                       mqbcmd::ClusterResult*             result);

    /// Get a modifiable reference to this object's queue helper.
    ClusterQueueHelper& queueHelper();

    /// Get a pointer to the ClusterStateRaft, or null if not in Raft mode.
    mqbraft::ClusterStateRaft* clusterStateRaft();

    /// Return the active storage provider (legacy: StorageManager, Raft:
    /// PartitionRaftManager).
    mqbi::StorageProvider* storageProvider();

    // ACCESSORS
    const mqbc::ClusterState* clusterState() const;

    const ClusterQueueHelper& queueHelper() const;
};

// ============================================================================
//                           INLINE DEFINITIONS
// ============================================================================

// -------------------------
// class ClusterOrchestrator
// -------------------------

// PRIVATE MANIPULATORS
inline mqbi::Dispatcher* ClusterOrchestrator::dispatcher()
{
    return d_clusterData_p->dispatcherClientData().dispatcher();
}

inline mqbc::ClusterAvailability& ClusterOrchestrator::availability()
{
    return d_clusterState_p->availability();
}

// PRIVATE ACCESSORS
inline bool ClusterOrchestrator::isLocal() const
{
    return d_clusterData_p->cluster().isLocal();
}

// MANIPULATORS
inline void ClusterOrchestrator::setStorageManager(mqbi::StorageManager* value)
{
    d_storageManager_p = value;
    d_stateManager_mp->setStorageManager(value);
}

inline ClusterQueueHelper& ClusterOrchestrator::queueHelper()
{
    return d_queueHelper;
}

// ACCESSORS
inline const mqbc::ClusterState* ClusterOrchestrator::clusterState() const
{
    // Held directly (set in 'init()') rather than via 'd_stateManager_mp',
    // which is null in Raft mode.  It is the same object the state manager was
    // constructed with in legacy mode.
    return d_clusterState_p;
}

inline const ClusterQueueHelper& ClusterOrchestrator::queueHelper() const
{
    return d_queueHelper;
}

}  // close package namespace
}  // close enterprise namespace

#endif
