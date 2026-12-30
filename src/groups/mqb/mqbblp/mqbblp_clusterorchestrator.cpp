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

#include <mqbblp_clusterorchestrator.h>

#include <mqbscm_version.h>
// MQB
#include <mqbblp_clusterstatemanager.h>
#include <mqbblp_storagemanager.h>
#include <mqbc_clusterstateledger.h>
#include <mqbc_clusterstatemanager.h>
#include <mqbc_clusterutil.h>
#include <mqbc_electorinfo.h>
#include <mqbc_incoreclusterstateledger.h>
#include <mqbcmd_messages.h>
#include <mqbevt_callbackevent.h>
#include <mqbevt_clusterstateevent.h>
#include <mqbi_queueengine.h>
#include <mqbi_storagemanager.h>
#include <mqbnet_cluster.h>
#include <mqbu_exit.h>

// BMQ
#include <bmqtsk_alarmlog.h>
#include <bmqu_memoutstream.h>
#include <bmqu_time.h>

// BDE
#include <bdlb_stringrefutil.h>
#include <bdld_datummapbuilder.h>
#include <bdlf_bind.h>
#include <bdlf_placeholder.h>
#include <bsl_cstddef.h>  // size_t
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslmf_movableref.h>
#include <bsls_assert.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace mqbi {
class Domain;
}

namespace mqbblp {

namespace {

/// Interval of `ClusterOrchestrator::onAvailabilityTick`.
const int k_AVAILABILITY_TICK_MS = 1000;

/// Do nothing.  Bound with the specified `contextSp`, so each copy of the
/// bound functor holds a reference to the stop context.
void holdStopContext(
    BSLA_MAYBE_UNUSED const bsl::shared_ptr<ClusterQueueHelper::StopContext>&
                            contextSp)
{
}

}  // close unnamed namespace

// ------------------------------------------------
// class ClusterOrchestrator::OnElectorEventFunctor
// ------------------------------------------------

ClusterOrchestrator::OnElectorEventFunctor::OnElectorEventFunctor(
    ClusterOrchestrator* orchestrator_p,
    const bmqp::Event&   event,
    mqbnet::ClusterNode* source_p)
: d_orchestrator_p(orchestrator_p)
, d_event(event)
, d_source_p(source_p)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_orchestrator_p);
}

ClusterOrchestrator::OnElectorEventFunctor::~OnElectorEventFunctor()
{
    // NOTHING
}

void ClusterOrchestrator::OnElectorEventFunctor::operator()() const
{
    // Thread: CLUSTER dispatcher
    d_orchestrator_p->processElectorEventDispatched(d_event, d_source_p);
}

// -------------------------
// class ClusterOrchestrator
// -------------------------

// PRIVATE MANIPULATORS
void ClusterOrchestrator::processElectorEventDispatched(
    const bmqp::Event&   event,
    mqbnet::ClusterNode* source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(event.isValid());
    BSLS_ASSERT_SAFE(source);

    if (d_clusterData_p->isSelfStopping()) {
        // No need to process the event since self is stopping.
        BALL_LOG_INFO << d_cluster_p->description()
                      << ": Not processing elector event from node "
                      << source->nodeDescription()
                      << " since self is stopping.";
        return;  // RETURN
    }

    d_elector_mp->processEvent(event, source);
}

void ClusterOrchestrator::onElectorStateChange(
    mqbnet::ElectorState::Enum            state,
    mqbnet::ElectorTransitionReason::Enum code,
    int                                   leaderNodeId,
    bsls::Types::Uint64                   term)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": ElectorStateChangeCb new state: " << state
                  << ", new code: " << code
                  << ", new leaderNodeId: " << leaderNodeId
                  << ", new term: " << term << ", old state: "
                  << d_clusterData_p->electorInfo().electorState()
                  << ", old leaderNodeId: "
                  << d_clusterData_p->electorInfo().leaderNodeId()
                  << ", old term: "
                  << d_clusterData_p->electorInfo().electorTerm();

    switch (state) {
    case mqbnet::ElectorState::e_DORMANT: {
        electorTransitionToDormant(leaderNodeId, term);
    } break;  // BREAK

    case mqbnet::ElectorState::e_FOLLOWER: {
        electorTransitionToFollower(leaderNodeId, term);
    } break;  // BREAK

    case mqbnet::ElectorState::e_CANDIDATE: {
        electorTransitionToCandidate(leaderNodeId, term);
    } break;  // BREAK

    case mqbnet::ElectorState::e_LEADER: {
        electorTransitionToLeader(leaderNodeId, term);
    } break;  // BREAK

    default: {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": Unknown new elector state: " << state
                      << ", new code: " << code
                      << ", new leaderNodeId: " << leaderNodeId
                      << ", new term: " << term << ", old state: "
                      << d_clusterData_p->electorInfo().electorState()
                      << ", old leaderNodeId: "
                      << d_clusterData_p->electorInfo().leaderNodeId()
                      << ", old term: "
                      << d_clusterData_p->electorInfo().electorTerm();
    }
    }
}

void ClusterOrchestrator::electorTransitionToDormant(
    BSLA_MAYBE_UNUSED int leaderNodeId,
    bsls::Types::Uint64   term)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(mqbnet::Elector::k_INVALID_NODE_ID == leaderNodeId);

    if (mqbnet::ElectorState::e_DORMANT ==
        d_clusterData_p->electorInfo().electorState()) {
        return;  // RETURN
    }

    switch (d_clusterData_p->electorInfo().electorState()) {
    case mqbnet::ElectorState::e_FOLLOWER: {
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_DORMANT,
            term,
            0,
            mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    case mqbnet::ElectorState::e_CANDIDATE: {
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_DORMANT,
            term,
            0,
            mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    case mqbnet::ElectorState::e_LEADER: {
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_DORMANT,
            term,
            0,
            mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    case mqbnet::ElectorState::e_DORMANT:
    default: BSLS_ASSERT(0 && "Unreachable by design");
    }
}

void ClusterOrchestrator::electorTransitionToFollower(int leaderNodeId,
                                                      bsls::Types::Uint64 term)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    mqbnet::ClusterNode* leaderNode =
        d_clusterData_p->membership().netCluster()->lookupNode(leaderNodeId);

#ifdef BSLS_ASSERT_SAFE_IS_ACTIVE
    if (mqbnet::Elector::k_INVALID_NODE_ID == leaderNodeId) {
        BSLS_ASSERT_SAFE(0 == leaderNode);
    }
#endif

    switch (d_clusterData_p->electorInfo().electorState()) {
    case mqbnet::ElectorState::e_FOLLOWER: {
        // Note that FOLLOWER -> FOLLOWER is a valid state transition in the
        // elector if the leadership changes.

        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_FOLLOWER,
            term,
            leaderNode,
            leaderNode ? mqbc::ElectorInfoLeaderStatus::e_PASSIVE
                       : mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    case mqbnet::ElectorState::e_CANDIDATE: {
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_FOLLOWER,
            term,
            leaderNode,
            leaderNode ? mqbc::ElectorInfoLeaderStatus::e_PASSIVE
                       : mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    case mqbnet::ElectorState::e_LEADER: {
        if (mqbnet::Cluster::k_INVALID_NODE_ID != leaderNodeId) {
            BSLS_ASSERT(d_clusterData_p->electorInfo().leaderNodeId() !=
                        leaderNodeId);
            // Went from leader to follower-with-leader.
        }
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_FOLLOWER,
            term,
            leaderNode,
            leaderNode ? mqbc::ElectorInfoLeaderStatus::e_PASSIVE
                       : mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK

    case mqbnet::ElectorState::e_DORMANT: {
        BSLS_ASSERT(mqbnet::Elector::k_INVALID_NODE_ID == leaderNodeId);
        d_clusterData_p->electorInfo().setElectorInfo(
            mqbnet::ElectorState::e_FOLLOWER,
            term,
            leaderNode,
            leaderNode ? mqbc::ElectorInfoLeaderStatus::e_PASSIVE
                       : mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
    } break;  // BREAK
    default: BSLS_ASSERT(0 && "Unreachable by design");
    }
}

void ClusterOrchestrator::electorTransitionToCandidate(
    BSLA_MAYBE_UNUSED int leaderNodeId,
    bsls::Types::Uint64   term)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(mqbnet::ElectorState::e_CANDIDATE !=
                d_clusterData_p->electorInfo().electorState());
    BSLS_ASSERT(mqbnet::Elector::k_INVALID_NODE_ID == leaderNodeId);

    d_clusterData_p->electorInfo().setElectorInfo(
        mqbnet::ElectorState::e_CANDIDATE,
        term,
        0,
        mqbc::ElectorInfoLeaderStatus::e_UNDEFINED);
}

void ClusterOrchestrator::electorTransitionToLeader(
    BSLA_MAYBE_UNUSED int leaderNodeId,
    bsls::Types::Uint64   term)
{
    // executed by the *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(
        d_clusterData_p->membership().netCluster()->selfNodeId() ==
        leaderNodeId);
    BSLS_ASSERT_SAFE(mqbnet::ElectorState::e_CANDIDATE ==
                     d_clusterData_p->electorInfo().electorState());

    // The 'leaderMessageSequence' of this node should NOT be updated with new
    // term and sequenceNum of zero, because it will be used during leader
    // sync phase.  It's ok to update elector info though, with this node
    // marked as a passive leader.
    d_clusterData_p->electorInfo().setElectorInfo(
        mqbnet::ElectorState::e_LEADER,
        term,
        d_clusterData_p->membership().selfNode(),
        mqbc::ElectorInfoLeaderStatus::e_PASSIVE);

    d_stateManager_mp->initiateLeaderSync(true);
}

void ClusterOrchestrator::registerQueueInfo(const bmqt::Uri& uri,
                                            int              partitionId,
                                            const mqbu::StorageKey& queueKey,
                                            const AppInfos&         appIdInfos,
                                            bool forceUpdate)
{
    // TODO_CSL: Legacy only.  Remove.

    // executed by the *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRemote());
    BSLS_ASSERT_SAFE(uri.isCanonical());

    bmqp_ctrlmsg::QueueInfo advisory(d_allocator_p);

    advisory.uri()         = uri.canonical();
    advisory.partitionId() = partitionId;
    queueKey.loadBinary(&advisory.key());

    mqbc::ClusterUtil::loadAppIdInfos(&advisory.appIds(), appIdInfos);

    d_stateManager_mp->registerQueueInfo(advisory, forceUpdate);
}

void ClusterOrchestrator::onPartitionPrimaryStatusDispatched(
    int          partitionId,
    int          status,
    unsigned int primaryLeaseId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    BSLS_ASSERT_SAFE(0 < primaryLeaseId);
    BSLS_ASSERT_SAFE(0 <= partitionId);
    BSLS_ASSERT_SAFE(static_cast<size_t>(partitionId) <
                     clusterState()->partitions().size());

    if (d_clusterData_p->isSelfStopping()) {
        return;  // RETURN
    }

    const mqbc::ClusterStatePartitionInfo& pinfo = clusterState()->partition(
        partitionId);

    if (pinfo.primaryNode() != d_clusterData_p->membership().selfNode()) {
        // Cluster state now sees a different node as the primary for this
        // partition.  Log and move on.

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: ignoring partition-primary sync notification "
                      << "because there is new primary now. LeaseId in "
                      << "notification: " << primaryLeaseId
                      << ". Current primary: "
                      << (pinfo.primaryNode()
                              ? pinfo.primaryNode()->nodeDescription()
                              : "** null **")
                      << ", current leaseId: " << pinfo.primaryLeaseId()
                      << ", current primary status: " << pinfo.primaryStatus();
        return;  // RETURN
    }

    if (pinfo.primaryLeaseId() != primaryLeaseId) {
        // Cluster state now sees a same (self) primary but different leaseId
        // for this partition.  Log and move on.

        // If same node was chosen as primary again, it must have a higher
        // leaseId ('onPrimaryLeaseIdBelowWriteHeadDispatched' raises the
        // leaseId of self).

        BSLS_ASSERT_SAFE(pinfo.primaryLeaseId() > primaryLeaseId);

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: ignoring partition-primary sync notification "
                      << "because primary (self) has different leaseId. "
                      << "LeaseId in notification: " << primaryLeaseId
                      << ". Current leaseId: " << pinfo.primaryLeaseId()
                      << ", current primary status: " << pinfo.primaryStatus();
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE ==
                     pinfo.primaryStatus());

    if (0 != status) {
        // `status` is **always** zero in FSM mode.  See
        // `do_transitionToActivePrimary()`
        BSLS_ASSERT_SAFE(!d_clusterConfig.clusterAttributes().isFSMWorkflow());

        // Primary (self) failed to sync partition. This scenario is
        // currently not handled, so we are exiting.  The leader should assign
        // a new primary if old primary fails to transition to ACTIVE status in
        // the stipulated time.

        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId
            << "]: primary node (self) failed to sync partition, rc: "
            << status << ", leaseId: " << primaryLeaseId << "."
            << BMQTSK_ALARMLOG_END;

        d_stateManager_mp->setPrimaryStatus(
            partitionId,
            bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE);

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: primary node (self) successfully synced the"
                  << " partition. Current leaseId: " << pinfo.primaryLeaseId();

    // Update primary status via cluster state manager which will also notify
    // the components observing the primary status.  Do *not* update the status
    // via 'pinfo' variable (it is declared as 'const' for this reason).
    d_stateManager_mp->setPrimaryStatus(partitionId,
                                        bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE);
}

void ClusterOrchestrator::onNodeUnavailable(mqbnet::ClusterNode* node)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(node);
    BSLS_ASSERT_SAFE(ns);

    BSLS_ASSERT_SAFE(bmqp_ctrlmsg::NodeStatus::E_UNAVAILABLE ==
                     ns->nodeStatus());

    // Peer has gone.  Drop all queue handles, if any, opened by the peer on
    // this node.

    dropPeerQueues(ns);

    if (d_cluster_p->isRaftEnabled()) {
        // If the peer is a primary, it stays the primary.  Only
        // 'onPartitionRaftLeadershipDispatched' changes a primary.  A peer
        // that keeps quorum stays the primary across a lost connection.
        //
        // The lost connection does invalidate the queue handles between this
        // node and the peer, in both directions:
        // 1. 'dropPeerQueues' above drops the handles that the peer opened on
        //    this node.
        // 2. The loop below handles this node's queues on partitions where
        //    the peer is the primary.  On this node these are remote queues.
        //    Their handles on the peer are gone.  The peer lost the
        //    connection too ('processNodeStateChangeEvent').  It ran this
        //    function for this node and dropped them in 'dropPeerQueues'
        //    (step 1 on the peer).  'onUpstreamNodeChange' resets each app of
        //    each queue in two places:
        //    - 'ClusterQueueHelper' marks its 'SubQueueContext' 'k_CLOSED'.
        //      The reopen check in 'restoreStateHelper' then sends a reopen.
        //    - 'RemoteQueue::onLostUpstream' marks its 'SubStreamContext'
        //      'e_STOPPED' with generation 0.  The remote queue then buffers
        //      PUTs and CONFIRMs until the next 'onOpenUpstream'.
        //
        // Nothing else resets them.  Both checks skip an app whose generation
        // (the leaseId) is unchanged.  A lost connection does not change the
        // leaseId.
        //
        // Legacy reaches the same reset through 'markOrphan' below.
        // 'markOrphan' clears the primary.  Raft cannot clear it.  Nothing
        // would set the primary back, because
        // 'onPartitionRaftLeadershipDispatched' runs only when the leader or
        // the term changes.  The partition would then have no primary
        // forever.
        const mqbc::ClusterState::PartitionsInfo& partitions =
            d_clusterState_p->partitions();
        for (size_t pid = 0; pid < partitions.size(); ++pid) {
            if (partitions[pid].primaryNode() == node) {
                d_queueHelper.onUpstreamNodeChange(0,  // upstream is gone
                                                   static_cast<int>(pid));
            }
        }

        return;  // RETURN
    }

    if (ns->primaryPartitions().empty()) {
        // Node was not primary for any partition.  Nothing else to do.

        return;  // RETURN
    }

    BALL_LOG_INFO_BLOCK
    {
        BALL_LOG_OUTPUT_STREAM << d_clusterData_p->identity().description()
                               << ": " << node->nodeDescription()
                               << " has gone down. " << "Node was primary for "
                               << ns->primaryPartitions().size()
                               << " partition(s): [";
        for (unsigned int i = 0; i < ns->primaryPartitions().size(); ++i) {
            BALL_LOG_OUTPUT_STREAM << ns->primaryPartitions()[i];
            if (i + 1 < ns->primaryPartitions().size()) {
                BALL_LOG_OUTPUT_STREAM << ", ";
            }
        }
        BALL_LOG_OUTPUT_STREAM << "]";
    }

    // Clear out the partitions assigned to 'node'.  TBD: this is done by
    // followers as well.  Is the correct behavior?  Should this be done only
    // by the leader, and followers should update the info only upon being
    // notified from the leader?
    d_stateManager_mp->markOrphan(ns->primaryPartitions(), node);

    if (mqbnet::ElectorState::e_LEADER !=
            d_clusterData_p->electorInfo().electorState() ||
        mqbc::ElectorInfoLeaderStatus::e_PASSIVE ==
            d_clusterData_p->electorInfo().leaderStatus() ||
        (!d_clusterConfig.clusterAttributes().isFSMWorkflow() &&
         bmqp_ctrlmsg::NodeStatus::E_AVAILABLE !=
             d_clusterData_p->membership().selfNodeStatus())) {
        // Nothing to do if self is not active leader, or if self is active
        // leader but is stopping.

        // In FSM mode, it is incorrect to check whether self is AVAILABLE,
        // because self could be healing while another node becomes
        // unavailable, and in that case self should still be able to reassign
        // primaries.  In legacy mode, self sets status to AVAILABLE
        // nonchalantly, and it works out by preventing us from returning
        // early.

        return;  // RETURN
    }

    // Self is active leader; assign new primary(s) to orphaned partitions.
    bsl::vector<bmqp_ctrlmsg::PartitionPrimaryInfo> partitions;
    d_stateManager_mp->assignPartitions(&partitions);

    // Broadcast new partition-primary mapping to followers.  It's ok to send
    // information for partitions whose mapping hasn't changed.
    d_stateManager_mp->sendClusterState(true,   // sendPartitionPrimaryInfo
                                        false,  // sendQueuesInfo
                                        0,
                                        partitions);
}

void ClusterOrchestrator::dropPeerQueues(mqbc::ClusterNodeSession* ns)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(ns);

    // Drop all queue handles, if any, opened by the peer (replica) identified
    // by the specified 'ns' on self node (primary or next upstream hop).  This
    // is equivalent to the scenario when a client stops or crashes without
    // explicitly closing all the queues.

    QueueHandleMap&    qhMap = ns->queueHandles();
    QueueHandleMapIter qit   = qhMap.begin();

    while (qit != qhMap.end()) {
        mqbi::QueueHandle* qh = qit->second.d_handle_p;
        BSLS_ASSERT_SAFE(qh);
        qh->clearClient(false);
        qh->drop();
        qhMap.erase(qit++);
    }
}

// CREATORS
ClusterOrchestrator::ClusterOrchestrator(
    mqbcfg::ClusterDefinition& clusterConfig,
    mqbi::Cluster*             cluster,
    mqbc::ClusterData*         clusterData,
    mqbc::ClusterState*        clusterState,
    bslma::Allocator*          allocator)
: d_allocator_p(allocator)
, d_allocators(d_allocator_p)
, d_isStarted(false)
, d_wasAvailableAdvisorySent(false)
, d_clusterConfig(clusterConfig)
, d_cluster_p(cluster)
, d_clusterData_p(clusterData)
, d_stateManager_mp()
, d_queueHelper(d_clusterData_p,
                clusterState,
                d_stateManager_mp.get(),
                allocator)
, d_elector_mp()
, d_clusterState_p(clusterState)
, d_storageManager_p(0)
, d_bufferedPrimaryStatusAdvisoryInfosVec(allocator)
{
    // executed by *ANY* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(allocator);
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_clusterData_p);

    init(clusterState);

    d_bufferedPrimaryStatusAdvisoryInfosVec.resize(
        d_clusterConfig.partitionConfig().numPartitions(),
        PrimaryStatusAdvisoryInfos(allocator));
}

ClusterOrchestrator::~ClusterOrchestrator()
{
    // executed by *ANY* thread

    BSLS_ASSERT(!d_isStarted && "stop() must be called");
}

// MANIPULATORS

void ClusterOrchestrator::init(mqbc::ClusterState* clusterState)
{
    if (d_cluster_p->isRaftEnabled()) {
        // Raft mode: create ClusterStateRaft and PartitionRaftManager.
        // Skip Elector and ClusterStateManager.

        d_clusterStateRaft_mp.load(
            new (*d_allocator_p) mqbraft::ClusterStateRaft(
                d_clusterData_p,
                clusterState,
                d_clusterConfig.partitionConfig(),
                // 'ClusterStateRaft' calls this when the CSL leader changes
                // and when a 'LeaderAdvisory' of the current CSL term
                // commits.  It calls this on the cluster dispatcher thread.
                bdlf::BindUtil::bind(
                    &ClusterOrchestrator::onClusterRaftLeadership,
                    this,
                    bdlf::PlaceHolders::_1,   // leaderId
                    bdlf::PlaceHolders::_2,   // term
                    bdlf::PlaceHolders::_3),  // haveCommit
                d_allocator_p),
            d_allocator_p);

        d_queueHelper.setClusterStateUpdater(d_clusterStateRaft_mp.get());

        availability().setCallbacks(
            bdlf::BindUtil::bind(&ClusterOrchestrator::activatePartition,
                                 this,
                                 bdlf::PlaceHolders::_1),  // partitionId
            bdlf::BindUtil::bind(&ClusterOrchestrator::onAvailable, this),
            bdlf::BindUtil::bind(
                &ClusterOrchestrator::transferPartitionLeadership,
                this,
                bdlf::PlaceHolders::_1));  // partitionId

        d_partitionRaftManager_mp.load(
            new (*d_allocator_p) mqbraft::PartitionRaftManager(
                d_clusterData_p,
                d_cluster_p,
                d_clusterData_p->domainFactory(),
                clusterState,
                d_clusterConfig,
                bdlf::BindUtil::bind(
                    &ClusterOrchestrator::onPartitionRaftLeadership,
                    this,
                    bdlf::PlaceHolders::_1,   // partitionId
                    bdlf::PlaceHolders::_2,   // leaderNodeId
                    bdlf::PlaceHolders::_3,   // term
                    bdlf::PlaceHolders::_4),  // haveCommit
                d_allocators.get("PartitionRaftManager")),
            d_allocator_p);

        d_queueHelper.setStorageManager(d_partitionRaftManager_mp.get());

        return;  // RETURN
    }

    if (d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
        d_stateManager_mp.load(
                new (*d_allocator_p) mqbc::ClusterStateManager(
                d_clusterConfig,
                d_cluster_p,
                d_clusterData_p,
                clusterState,
                ClusterStateManager::ClusterStateLedgerMp(
                    bslma::ManagedPtrUtil::allocateManaged<
                        mqbc::IncoreClusterStateLedger>(
                        d_allocators.get("ClusterStateLedger"),
                        d_clusterConfig,
                        d_clusterData_p,
                        clusterState,
                        &d_clusterData_p->blobSpPool())),
                d_clusterConfig.clusterAttributes()
                    .clusterFsmWatchdogTimeoutSec(),
                d_clusterConfig.clusterAttributes()
                    .clusterFsmWatchdogNumRetries(),
                d_allocators.get("ClusterStateManager")),
            d_allocator_p);
    }
    else {
        d_stateManager_mp.load(
                new (*d_allocator_p) ClusterStateManager(
                d_clusterConfig,
                d_cluster_p,
                d_clusterData_p,
                clusterState,
                ClusterStateManager::ClusterStateLedgerMp(
                    bslma::ManagedPtrUtil::allocateManaged<
                        mqbc::IncoreClusterStateLedger>(
                        d_allocators.get("ClusterStateLedger"),
                        d_clusterConfig,
                        d_clusterData_p,
                        clusterState,
                        &d_clusterData_p->blobSpPool())),
                d_allocators.get("ClusterStateManager")),
            d_allocator_p);
    }

    d_queueHelper.setClusterStateUpdater(d_stateManager_mp.get());

    d_stateManager_mp->setAfterPartitionPrimaryAssignmentCb(
        bdlf::BindUtil::bindS(
            d_allocator_p,
            &ClusterQueueHelper::afterPartitionPrimaryAssignment,
            &d_queueHelper,
            bdlf::PlaceHolders::_1,    // partitionId
            bdlf::PlaceHolders::_2,    // primary
            bdlf::PlaceHolders::_3));  // status
}

int ClusterOrchestrator::start(bsl::ostream& errorDescription)
{
    // executed by the cluster *DISPATCHER* thread

    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    enum {
        rc_SUCCESS                       = 0,
        rc_ELECTOR_FAILURE               = -1,
        rc_CLUSTER_STATE_MANAGER_FAILURE = -2
    };

    if (d_isStarted) {
        return rc_SUCCESS;  // RETURN
    }

    if (d_cluster_p->isRaftEnabled()) {
        // Raft mode: start ClusterStateRaft.
        // Skip Elector and ClusterStateManager start.

        BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

        int rc = d_clusterStateRaft_mp->start(errorDescription);
        if (rc != 0) {
            return rc * 10 + rc_CLUSTER_STATE_MANAGER_FAILURE;  // RETURN
        }

        bsls::TimeInterval tickInterval;
        tickInterval.addMilliseconds(k_AVAILABILITY_TICK_MS);
        d_clusterData_p->scheduler().scheduleRecurringEvent(
            &d_availabilityTickHandle,
            tickInterval,
            bdlf::BindUtil::bind(&ClusterOrchestrator::onAvailabilityTick,
                                 this));

        d_isStarted = true;
        return rc_SUCCESS;
    }

    // Legacy mode: start Elector and ClusterStateManager

    if (isLocal()) {
        mqbcfg::ElectorConfig& electorCfg    = d_clusterConfig.elector();
        electorCfg.initialWaitTimeoutMs()    = 0;
        electorCfg.electionResultTimeoutMs() = 0;
    }

    int rc = d_stateManager_mp->start(errorDescription);

    if (rc != 0) {
        return rc * 10 + rc_CLUSTER_STATE_MANAGER_FAILURE;  // RETURN
    }

    bmqp_ctrlmsg::LeaderMessageSequence ledgerLSN;
    rc = d_stateManager_mp->latestLedgerLSN(&ledgerLSN);
    if (rc == 0) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Latest LSN fetched from the cluster state ledger: "
                      << mqbc::printLSN(ledgerLSN);
    }
    else {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": Failed to fetch latest LSN from the cluster state"
                      << " ledger, rc: " << rc << ". Using default value: "
                      << mqbc::printLSN(ledgerLSN);
    }

    d_clusterData_p->electorInfo().setLeaderMessageSequence(ledgerLSN);

    using namespace bdlf::PlaceHolders;
    d_elector_mp.load(
        new (*d_allocator_p) mqbnet::Elector(
            d_clusterConfig.elector(),
            &d_clusterData_p->cluster(),
            &d_clusterData_p->quorumManager(),
            bdlf::BindUtil::bind(&ClusterOrchestrator::onElectorStateChange,
                                 this,
                                 _1,   // ElectorState
                                 _2,   // ElectorTransitionCode
                                 _3,   // LeaderNodeId
                                 _4),  // Term
            ledgerLSN.electorTerm(),
            &d_clusterData_p->blobSpPool(),
            d_allocators.get("Elector")),
        d_allocator_p);

    rc = d_elector_mp->start();
    if (rc != 0) {
        errorDescription << "Failed to start elector";
        return rc * 10 + rc_ELECTOR_FAILURE;  // RETURN
    }

    d_isStarted = true;
    return rc_SUCCESS;
}

void ClusterOrchestrator::stop()
{
    // executed by the cluster *DISPATCHER* thread

    if (!d_isStarted) {
        return;  // RETURN
    }

    d_isStarted = false;

    BSLS_ASSERT_SAFE(d_clusterData_p);
    d_clusterData_p->scheduler().cancelEventAndWait(
        &d_consumptionMonitorEventHandle);

    if (d_cluster_p->isRaftEnabled()) {
        d_clusterData_p->scheduler().cancelEventAndWait(
            &d_availabilityTickHandle);
        if (d_clusterStateRaft_mp) {
            d_clusterStateRaft_mp->stop();
        }
        return;  // RETURN
    }

    d_stateManager_mp->stop();

    BSLS_ASSERT_SAFE(d_elector_mp);
    d_elector_mp->stop();
}

void ClusterOrchestrator::updateDatumStats(
    mqbc::ClusterNodeSession* nodeSession)
{
    bsl::vector<mqbc::ClusterNodeSession*> nodes;
    if (nodeSession == 0) {
        ClusterNodeSessionMapIter iter =
            d_clusterData_p->membership().clusterNodeSessionMap().begin();
        ClusterNodeSessionMapIter endIter =
            d_clusterData_p->membership().clusterNodeSessionMap().end();
        for (; iter != endIter; ++iter) {
            nodes.push_back((iter->second).get());
        }
    }
    else {
        nodes.push_back(nodeSession);
    }

    bsl::string leader = "";
    if (d_clusterData_p->electorInfo().leaderNode() != 0) {
        leader = d_clusterData_p->electorInfo().leaderNode()->hostName();
    }
    else {
        leader = "(No leader)";
    }

    int status = 0;
    for (size_t i = 0; i < nodes.size(); ++i) {
        // status is -1 if node is self, 0 if node is down, 1 if node is up
        if (d_clusterData_p->membership().selfNodeSession() == nodes[i]) {
            status = -1;
        }
        else {
            status = nodes[i]->clusterNode()->isAvailable();
        }

        bslma::Allocator* alloc = nodes[i]->statContext()->datumAllocator();
        ManagedDatumMp    datum = nodes[i]->statContext()->datum();

        bdld::DatumMapBuilder builder(alloc);
        builder.pushBack("leader", bdld::Datum::copyString(leader, alloc));
        builder.pushBack("status", bdld::Datum::createInteger(status));
        builder.pushBack("isProxy", bdld::Datum::createInteger(false));

        datum->adopt(builder.commit());
    }
}

void ClusterOrchestrator::transitionToAvailable()
{
    // executed by the *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    d_clusterData_p->membership().setSelfNodeStatus(
        bmqp_ctrlmsg::NodeStatus::E_AVAILABLE);

    if (!d_wasAvailableAdvisorySent) {
        bmqp_ctrlmsg::ControlMessage  controlMsg;
        bmqp_ctrlmsg::ClusterMessage& clusterMsg =
            controlMsg.choice().makeClusterMessage();
        bmqp_ctrlmsg::NodeStatusAdvisory& advisory =
            clusterMsg.choice().makeNodeStatusAdvisory();
        advisory.status() = bmqp_ctrlmsg::NodeStatus::E_AVAILABLE;
        d_clusterData_p->messageTransmitter().broadcastMessage(
            controlMsg,
            d_clusterData_p->transportManager());

        d_wasAvailableAdvisorySent = true;
    }

    BALL_LOG_INFO
        << "\n      ___  _    __ ___     ____ __     ___     ____   __     "
           "______"
        << "\n     /   || |  / //   |   /  _// /    /   |   / __ ) / /    / "
           "____/"
        << "\n    / /| || | / // /| |   / / / /    / /| |  / __  |/ /    / __/"
        << "\n   / ___ || |/ // ___ | _/ / / /___ / ___ | / /_/ // /___ / /___"
        << "\n  /_/  |_||___//_/  |_|/___//_____//_/  |_|/_____//_____//_____/"
        << "  " << d_cluster_p->description() << "\n";

    BALL_LOG_INFO << d_cluster_p->description() << " is available";

    if (isLocal() && d_storageManager_p) {
        // 'd_storageManager_p' is null in Raft mode.
        d_storageManager_p->gcUnrecognizedDomainQueues();
    }
}

void ClusterOrchestrator::processStopRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::StopRequest& stopRequest =
        request.choice().clusterMessage().choice().stopRequest();
    const bsl::string& name = d_cluster_p->name();

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(source);
    BSLS_ASSERT_SAFE(ns);
    BSLS_ASSERT_SAFE(ns->clusterNode() == source);

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE != ns->nodeStatus()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": received StopRequest from "
                      << source->nodeDescription()
                      << ", but node is not AVAILABLE.  Current status: "
                      << ns->nodeStatus();

        bmqp_ctrlmsg::ControlMessage response;

        response.choice()
            .makeClusterMessage()
            .choice()
            .makeStopResponse()
            .clusterName() = name;
        response.rId()     = request.rId();

        d_clusterData_p->messageTransmitter().sendMessage(response, source);
        return;  // RETURN
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": received StopRequest [" << stopRequest << "] from "
                  << source->nodeDescription()
                  << ", current status: " << ns->nodeStatus()
                  << ", new status: " << bmqp_ctrlmsg::NodeStatus::E_STOPPING;

    processNodeStoppingNotification(ns, &request);

    bmqp_ctrlmsg::NodeStatus::Value selfStatus =
        d_clusterData_p->membership().selfNodeStatus();
    ns->setNodeStatus(bmqp_ctrlmsg::NodeStatus::E_STOPPING, selfStatus);
}

void ClusterOrchestrator::processClusterStateFSMMessage(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(d_clusterConfig.clusterAttributes().isFSMWorkflow());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(message.choice()
                    .clusterMessage()
                    .choice()
                    .isClusterStateFSMMessageValue());

    if (d_clusterData_p->isSelfStopping()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Not processing cluster state FSM message : "
                      << message << " from " << source->nodeDescription()
                      << " since self is stopping";

        return;  // RETURN
    }

    typedef bmqp_ctrlmsg::ClusterStateFSMMessageChoice MsgChoice;  // shortcut
    switch (message.choice()
                .clusterMessage()
                .choice()
                .clusterStateFSMMessage()
                .choice()
                .selectionId()) {
    case MsgChoice::SELECTION_ID_FOLLOWER_L_S_N_REQUEST: {
        d_stateManager_mp->processFollowerLSNRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_REGISTRATION_REQUEST: {
        d_stateManager_mp->processRegistrationRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_FOLLOWER_CLUSTER_STATE_REQUEST: {
        d_stateManager_mp->processFollowerClusterStateRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_FOLLOWER_L_S_N_RESPONSE: BSLA_FALLTHROUGH;
    case MsgChoice::SELECTION_ID_REGISTRATION_RESPONSE: BSLA_FALLTHROUGH;
    case MsgChoice::SELECTION_ID_FOLLOWER_CLUSTER_STATE_RESPONSE: {
        BSLS_ASSERT_SAFE(!message.rId().isNull());

        d_cluster_p->processResponse(message);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_UNDEFINED: BSLA_FALLTHROUGH;
    default: {
        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description()
            << ": unexpected clusterMessage:" << message
            << BMQTSK_ALARMLOG_END;
    } break;  // BREAK
    }
}

void ClusterOrchestrator::processPartitionMessage(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(d_clusterConfig.clusterAttributes().isFSMWorkflow());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(
        message.choice().clusterMessage().choice().isPartitionMessageValue());

    if (d_clusterData_p->isSelfStopping()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Not processing partition message : " << message
                      << " from " << source->nodeDescription()
                      << " since self is stopping";

        return;  // RETURN
    }

    typedef bmqp_ctrlmsg::PartitionMessageChoice MsgChoice;  // shortcut
    switch (message.choice()
                .clusterMessage()
                .choice()
                .partitionMessage()
                .choice()
                .selectionId()) {
    case MsgChoice::SELECTION_ID_REPLICA_STATE_REQUEST: {
        d_storageManager_p->processReplicaStateRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_PRIMARY_STATE_REQUEST: {
        d_storageManager_p->processPrimaryStateRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_REPLICA_DATA_REQUEST: {
        d_storageManager_p->processReplicaDataRequest(message, source);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_REPLICA_STATE_RESPONSE: BSLA_FALLTHROUGH;
    case MsgChoice::SELECTION_ID_PRIMARY_STATE_RESPONSE: BSLA_FALLTHROUGH;
    case MsgChoice::SELECTION_ID_REPLICA_DATA_RESPONSE: {
        BSLS_ASSERT_SAFE(!message.rId().isNull());

        d_cluster_p->processResponse(message);
    } break;  // BREAK
    case MsgChoice::SELECTION_ID_UNDEFINED: BSLA_FALLTHROUGH;
    default: {
        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description()
            << ": unexpected clusterMessage:" << message
            << BMQTSK_ALARMLOG_END;
    } break;  // BREAK
    }
}

void ClusterOrchestrator::processNodeStoppingNotification(
    mqbc::ClusterNodeSession*           ns,
    const bmqp_ctrlmsg::ControlMessage* request)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // If 'source' is the leader, mark it as passive.

    if (ns->clusterNode() == d_clusterData_p->electorInfo().leaderNode()) {
        d_clusterData_p->electorInfo().setLeaderStatus(
            mqbc::ElectorInfoLeaderStatus::e_PASSIVE);
        if (d_cluster_p->isRaftEnabled()) {
            availability().onCslLeaderStopping();
        }
    }

    // Cancel all pending requests to this stopping node
    bmqp_ctrlmsg::ControlMessage response;
    bmqp_ctrlmsg::Status&        failure = response.choice().makeStatus();
    failure.category() = bmqp_ctrlmsg::StatusCategory::E_CANCELED;
    failure.code()     = mqbi::ClusterErrorCode::e_STOPPING;
    failure.message()  = "Peer node is stopping";

    d_clusterData_p->requestManager().cancelGroupRequests(
        response,
        ns->clusterNode()->nodeId());

    // Replica makes all open queues buffer PUTs (by calling 'onOpenUpstream').
    bsl::shared_ptr<ClusterQueueHelper::StopContext> context_sp =
        d_queueHelper.processNodeStoppingNotification(ns->clusterNode(),
                                                      request,
                                                      ns);

    // For each partition for which self is primary, notify the StorageMgr
    // about the status of a peer node.  Self may end up issuing a
    // (non-scheduled) sync point to the node.

    // 'processNodeStoppingNotification' is blocking for Primary (non-blocking)
    // for Replicas.
    if (!d_cluster_p->isRaftEnabled()) {
        const bsl::vector<int>& partitions = d_clusterData_p->membership()
                                                 .selfNodeSession()
                                                 ->primaryPartitions();
        for (int i = static_cast<int>(partitions.size()) - 1; 0 <= i; --i) {
            d_storageManager_p->processReplicaStatusAdvisory(
                partitions[i],
                ns->clusterNode(),
                bmqp_ctrlmsg::NodeStatus::E_STOPPING);
        }

        bslmt::Latch latch(partitions.size());

        for (int i = static_cast<int>(partitions.size()) - 1; 0 <= i; --i) {
            d_storageManager_p->fileStore(partitions[i])
                .execute(bdlf::BindUtil::bind(&bslmt::Latch::arrive, &latch));
        }

        latch.wait();
    }
    else if (d_partitionRaftManager_mp) {
        // The stopping peer is still connected.  It closes its channels after
        // the StopResponse.
        // 1. Propose a sync point on every partition self leads, once that
        //    partition's become-leader sync point is proposed.  The sync
        //    point follows every record already in the log.
        // 2. Each partition holds a reference to 'context_sp' until the
        //    peer's 'matchIndex' reaches the sync point, or until
        //    'PartitionRaft::checkIfCanSendStopResponse' gives up.  The
        //    StopResponse goes out when the last reference drops.
        // Unlike the legacy branch above, this does not block the cluster
        // dispatcher thread.
        d_partitionRaftManager_mp->onPeerNodeStopping(
            ns->clusterNode()->nodeId(),
            bdlf::BindUtil::bindS(d_allocator_p,
                                  &holdStopContext,
                                  context_sp));
    }

    context_sp.reset();
}

void ClusterOrchestrator::processNodeStatusAdvisory(
    const bmqp_ctrlmsg::ControlMessage& advisory,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(advisory.choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(advisory.choice()
                         .clusterMessage()
                         .choice()
                         .isNodeStatusAdvisoryValue());

    // This advisory is received by all peers in the cluster whenever the
    // 'source' node changes its status (eg STARTING -> AVAILABLE, AVAILABLE ->
    // STOPPING, etc).

    const bmqp_ctrlmsg::NodeStatusAdvisory& nsAdvisory =
        advisory.choice().clusterMessage().choice().nodeStatusAdvisory();

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(source);
    BSLS_ASSERT_SAFE(ns);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": received node status advisory from "
                  << source->nodeDescription()
                  << ", current status: " << ns->nodeStatus()
                  << ", new status: " << nsAdvisory.status();

    bmqp_ctrlmsg::NodeStatus::Value selfStatus =
        d_clusterData_p->membership().selfNodeStatus();
    ns->setNodeStatus(nsAdvisory.status(), selfStatus);

    if (bmqp_ctrlmsg::NodeStatus::E_STARTING == nsAdvisory.status()) {
        return;  // RETURN
    }

    if (bmqp_ctrlmsg::NodeStatus::E_UNAVAILABLE == nsAdvisory.status()) {
        onNodeUnavailable(source);

        // Nothing else to do for follower as well as the leader.

        return;  // RETURN
    }

    if (bmqp_ctrlmsg::NodeStatus::E_STOPPING == nsAdvisory.status()) {
        processNodeStoppingNotification(ns, 0);
        return;  // RETURN
    }

    if (bmqp_ctrlmsg::NodeStatus::E_STOPPING == selfStatus) {
        return;  // RETURN
    }

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE == nsAdvisory.status()) {
        if (d_cluster_p->isRaftEnabled()) {
            // 'onNodeAvailable' processes open-queue requests buffered until
            // their primary is AVAILABLE.  The peer may be that primary.
            d_queueHelper.onNodeAvailable();
            return;  // RETURN
        }

        if (mqbnet::ElectorState::e_LEADER ==
                d_clusterData_p->electorInfo().electorState() &&
            mqbc::ElectorInfoLeaderStatus::e_ACTIVE ==
                d_clusterData_p->electorInfo().leaderStatus()) {
            // In FSM mode, the Cluster FSM will take care of keeping the
            // follower up-to-date.
            if (!d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
                // Self is ACTIVE leader.  Although self has sent leader
                // advisory to 'source' when 'source' came up (see
                // 'processNodeStateChange'), it sends the advisory again, in
                // case 'source' ignored the previous advisory due to not
                // recognizing self as leader.  Although self does send a
                // leader heartbeat to 'source', but due to race related to
                // thread scheduling, 'source' may see that heartbeat after the
                // first advisory.

                d_stateManager_mp->sendClusterState(
                    true,  // sendPartitionPrimaryInfo
                    true,  // sendQueuesInfo
                    source);
            }
        }
        else if (d_clusterConfig.clusterAttributes().isFSMWorkflow() &&
                 source->nodeId() ==
                     d_clusterData_p->electorInfo().leaderNodeId()) {
            d_queueHelper.onLeaderAvailable();
        }

        // For each partition for which self is primary, notify the storageMgr
        // about the status of a peer node.  Self may end up issuing a primary
        // status advisory and a (non-scheduled) sync point to the node.  Note
        // that this was done upon receiving the 'STARTING' node status
        // advisory from the 'source' as well, but given the connection
        // initiation logic (node with smaller Id initiates the connection to
        // node with higher Id) plus the amount of time spent by 'source' in
        // recovery, plus thread-scheduling in the 'source', 'source' may end
        // up sending only AVAILABLE status advisory (doesn't see STARTING
        // status advisory).

        const bsl::vector<int>& partitions = d_clusterData_p->membership()
                                                 .selfNodeSession()
                                                 ->primaryPartitions();
        for (int i = static_cast<int>(partitions.size()) - 1; 0 <= i; --i) {
            d_storageManager_p->processReplicaStatusAdvisory(
                partitions[i],
                source,
                nsAdvisory.status());
        }

        return;  // RETURN
    }
}

void ClusterOrchestrator::processNodeStateChangeEvent(
    mqbnet::ClusterNode* node,
    bool                 isAvailable)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // IMPORTANT: Handling of this event must remain idempotent.  See notes in
    // Cluster.startDispatched() for details.

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": received node state change notification for node "
                  << node->nodeDescription() << ". Status: "
                  << (isAvailable ? "available" : "unavailable");

    if (!d_cluster_p->isRaftEnabled()) {
        // Forward the event to elector.  If self is leader and 'node' became
        // available, elector issues an immediate heartbeat to 'node'.
        d_elector_mp->processNodeStatus(node, isAvailable);
    }

    // Update self's view of the 'node'.

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(node);
    BSLS_ASSERT_SAFE(ns);

    bmqp_ctrlmsg::NodeStatus::Value selfStatus =
        d_clusterData_p->membership().selfNodeStatus();
    if (isAvailable) {
        if (bmqp_ctrlmsg::NodeStatus::E_UNAVAILABLE == ns->nodeStatus()) {
            // Current status of the peer node is unavailable, which means we
            // are seeing this 'available' event for *this* instance of the
            // peer for the first time.  Bump up peer's instance ID.

            ns->createQueueHandleRequesterContext();

            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << ": bumped up requesterId of peer node "
                          << node->nodeDescription() << " to: "
                          << ns->handleRequesterContext()->requesterId();
        }

        // Node is connected, but we don't know its status as of yet so we mark
        // it appropriately.

        ns->setNodeStatus(bmqp_ctrlmsg::NodeStatus::E_UNKNOWN, selfStatus);

        // Send self's status to the node.

        bmqp_ctrlmsg::ControlMessage  controlMsg;
        bmqp_ctrlmsg::ClusterMessage& clusterMsg =
            controlMsg.choice().makeClusterMessage();
        bmqp_ctrlmsg::NodeStatusAdvisory& advisory =
            clusterMsg.choice().makeNodeStatusAdvisory();

        advisory.status() = selfStatus;
        d_clusterData_p->messageTransmitter().sendMessage(controlMsg, node);

        updateDatumStats(ns);

        if (bmqp_ctrlmsg::NodeStatus::E_STOPPING == selfStatus) {
            return;  // RETURN
        }

        if (d_cluster_p->isRaftEnabled()) {
            return;  // RETURN
        }

        if (d_clusterData_p->electorInfo().isSelfActiveLeader()) {
            // In FSM mode, the Cluster FSM will take care of keeping the
            // follower up-to-date.
            if (!d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
                BALL_LOG_INFO
                    << d_clusterData_p->identity().description()
                    << ": leader (self) is ACTIVE; will send leader"
                    << " advisory to new node: " << node->nodeDescription();

                d_stateManager_mp->sendClusterState(
                    true,  // sendPartitionPrimaryInfo
                    true,  // sendQueuesInfo
                    node);
            }
        }

        // For each partition for which self is primary, notify the storageMgr
        // about the status of a peer node.  Self may end up issuing a primary
        // status advisory and a (non-scheduled) sync point to the node.

        const bsl::vector<int>& partitions = d_clusterData_p->membership()
                                                 .selfNodeSession()
                                                 ->primaryPartitions();
        for (int i = static_cast<int>(partitions.size()) - 1; 0 <= i; --i) {
            d_storageManager_p->processReplicaStatusAdvisory(
                partitions[i],
                node,
                bmqp_ctrlmsg::NodeStatus::E_UNKNOWN);
        }

        return;  // RETURN
    }

    // 'node' has gone down.  Mark it as UNAVAILABLE.

    ns->setNodeStatus(bmqp_ctrlmsg::NodeStatus::E_UNAVAILABLE, selfStatus);

    // Cancel all outstanding requests to that node, with the 'CANCELED'
    // category and the 'e_NODE_DOWN' code.

    bmqp_ctrlmsg::ControlMessage response;
    bmqp_ctrlmsg::Status&        failure = response.choice().makeStatus();
    failure.category() = bmqp_ctrlmsg::StatusCategory::E_CANCELED;
    failure.code()     = mqbi::ClusterErrorCode::e_NODE_DOWN;
    failure.message()  = "Lost connection with peer node";

    d_clusterData_p->requestManager().cancelGroupRequests(response,
                                                          node->nodeId());

    // Note that if the 'node' went down gracefully, 'onNodeUnavailable' would
    // have also been called in
    // 'processNodeStatusAdvisory(state=NodeStatus::E_UNAVAILABLE)', so
    // 'onNodeUnavailable' will be executed again below.  This is ok.

    onNodeUnavailable(node);
}

void ClusterOrchestrator::processElectorEvent(const bmqp::Event&   event,
                                              mqbnet::ClusterNode* source)
{
    // executed by *IO* thread

    BSLS_ASSERT_SAFE(event.isElectorEvent());

    if (isLocal()) {
        // We shouldn't be getting any elector related messages if its a local
        // cluster.
        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description()
            << " received an elector event from node "
            << source->nodeDescription() << " in local cluster setup."
            << BMQTSK_ALARMLOG_END;
        return;  // RETURN
    }

    // Enqueue elector events in the dispatcher thread as well.  Note that its
    // important that elector events are processed in the dispatcher thread
    // too, otherwise, depending upon thread scheduling, a new node may get
    // certain events "out of order" (some cases were found out while testing).

    // TODO(678098): revisit, make per-IO thread contexts
    bsl::shared_ptr<mqbevt::CallbackEvent> event_sp =
        dispatcher()
            ->getDefaultEventSource()
            ->getEvent<mqbevt::CallbackEvent>();
    event_sp->callback()
        .createInplace<ClusterOrchestrator::OnElectorEventFunctor>(this,
                                                                   event,
                                                                   source);

    dispatcher()->dispatchEvent(bslmf::MovableRefUtil::move(event_sp),
                                d_cluster_p);
}

void ClusterOrchestrator::processLeaderSyncStateQuery(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    d_stateManager_mp->processLeaderSyncStateQuery(message, source);
}

void ClusterOrchestrator::processQueueAssignmentRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbnet::ClusterNode*                requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (d_cluster_p->isRaftEnabled()) {
        d_clusterStateRaft_mp->processQueueAssignmentRequest(request,
                                                             requester);
    }
    else {
        d_stateManager_mp->processQueueAssignmentRequest(request, requester);
    }
}

void ClusterOrchestrator::processQueueUnassignmentRequest(
    const bmqp_ctrlmsg::ControlMessage& request,
    mqbnet::ClusterNode*                requester)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // All modes handle unassignment the same way.  The queue helper calls
    // 'unassignQueue' on its cluster state updater.
    queueHelper().processQueueUnassignmentRequest(request, requester);
}

void ClusterOrchestrator::processLeaderSyncDataQuery(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    d_stateManager_mp->processLeaderSyncDataQuery(message, source);
}

void ClusterOrchestrator::processClusterStateEvent(
    const mqbevt::ClusterStateEvent& event)
{
    // executed by *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(event.clusterNode());

    if (d_clusterData_p->isSelfStopping()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Not processing cluster state record event from "
                      << event.clusterNode()->nodeDescription()
                      << " since self is stopping";

        return;  // RETURN
    }

    d_stateManager_mp->processClusterStateEvent(event);
}

void ClusterOrchestrator::processStorageSyncRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(message.choice()
                    .clusterMessage()
                    .choice()
                    .isStorageSyncRequestValue());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = message.rId();

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE !=
        d_clusterData_p->membership().selfNodeStatus()) {
        const bmqp_ctrlmsg::StorageSyncRequest& req =
            message.choice().clusterMessage().choice().storageSyncRequest();

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": unable to serve storage sync request " << req
                      << " from node " << source->nodeDescription()
                      << " because self is not available. Self status: "
                      << d_clusterData_p->membership().selfNodeStatus();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category() = bmqp_ctrlmsg::StatusCategory::E_NOT_READY;
        status.code()     = -1;
        status.message()  = "Node is not available.";
        d_clusterData_p->messageTransmitter().sendMessage(controlMsg, source);
        return;  // RETURN
    }

    d_storageManager_p->processStorageSyncRequest(message, source);
}

void ClusterOrchestrator::processPartitionSyncStateRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(message.choice()
                    .clusterMessage()
                    .choice()
                    .isPartitionSyncStateQueryValue());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = message.rId();

    // Node must be AVAILABLE to serve partition-sync state request.

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE !=
        d_clusterData_p->membership().selfNodeStatus()) {
        const bmqp_ctrlmsg::PartitionSyncStateQuery& req =
            message.choice()
                .clusterMessage()
                .choice()
                .partitionSyncStateQuery();

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": unable to serve partition sync state request: "
                      << req << " from node " << source->nodeDescription()
                      << " because self is not AVAILABLE. Self status: "
                      << d_clusterData_p->membership().selfNodeStatus();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category() = bmqp_ctrlmsg::StatusCategory::E_NOT_READY;
        status.code()     = -1;
        status.message()  = "Node is not available.";
        d_clusterData_p->messageTransmitter().sendMessage(controlMsg, source);
        return;  // RETURN
    }

    d_storageManager_p->processPartitionSyncStateRequest(message, source);
}

void ClusterOrchestrator::processPartitionSyncDataRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(message.choice()
                    .clusterMessage()
                    .choice()
                    .isPartitionSyncDataQueryValue());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = message.rId();

    // Node must be AVAILABLE to serve partition-sync data request.

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE !=
        d_clusterData_p->membership().selfNodeStatus()) {
        const bmqp_ctrlmsg::PartitionSyncDataQuery& req =
            message.choice()
                .clusterMessage()
                .choice()
                .partitionSyncDataQuery();

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": unable to serve partition sync data request: "
                      << req << " from node " << source->nodeDescription()
                      << " because self is not AVAILABLE. Self status: "
                      << d_clusterData_p->membership().selfNodeStatus();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category() = bmqp_ctrlmsg::StatusCategory::E_NOT_READY;
        status.code()     = -1;
        status.message()  = "Node is not available.";
        d_clusterData_p->messageTransmitter().sendMessage(controlMsg, source);
        return;  // RETURN
    }

    d_storageManager_p->processPartitionSyncDataRequest(message, source);
}

void ClusterOrchestrator::processPartitionSyncDataRequestStatus(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT(message.choice().isClusterMessageValue());
    BSLS_ASSERT(message.choice()
                    .clusterMessage()
                    .choice()
                    .isPartitionSyncDataQueryStatusValue());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = message.rId();

    if (bmqp_ctrlmsg::NodeStatus::E_AVAILABLE !=
        d_clusterData_p->membership().selfNodeStatus()) {
        const bmqp_ctrlmsg::PartitionSyncDataQueryStatus& req =
            message.choice()
                .clusterMessage()
                .choice()
                .partitionSyncDataQueryStatus();

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": unable to serve partition sync data query status: "
                      << req << " from node " << source->nodeDescription()
                      << " because self is not AVAILABLE. Self status: "
                      << d_clusterData_p->membership().selfNodeStatus();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category() = bmqp_ctrlmsg::StatusCategory::E_NOT_READY;
        status.code()     = -1;
        status.message()  = "Node is not available.";
        d_clusterData_p->messageTransmitter().sendMessage(controlMsg, source);
        return;  // RETURN
    }

    d_storageManager_p->processPartitionSyncDataRequestStatus(message, source);
}

void ClusterOrchestrator::processPrimaryStatusAdvisory(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // This routine is invoked when the status of a primary 'source' node has
    // changed.

    BSLS_ASSERT_SAFE(source);
    BSLS_ASSERT_SAFE(message.choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(message.choice()
                         .clusterMessage()
                         .choice()
                         .isPrimaryStatusAdvisoryValue());

    const bmqp_ctrlmsg::PrimaryStatusAdvisory& primaryAdv =
        message.choice().clusterMessage().choice().primaryStatusAdvisory();

    processPrimaryStatusAdvisoryImpl(primaryAdv, source);
}

void ClusterOrchestrator::processPrimaryStatusAdvisoryImpl(
    const bmqp_ctrlmsg::PrimaryStatusAdvisory& primaryAdv,
    mqbnet::ClusterNode*                       source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    // This routine is invoked when the status of a primary 'source' node has
    // changed.

    if (d_clusterData_p->isSelfStopping()) {
        // No need to process the advisory since self is stopping.
        BALL_LOG_INFO << d_cluster_p->description() << " Partition ["
                      << primaryAdv.partitionId() << "]: "
                      << "Not processing primary status advisory since"
                      << " self is stopping.";
        return;  // RETURN
    }

    if (0 > primaryAdv.partitionId() ||
        static_cast<size_t>(primaryAdv.partitionId()) >=
            clusterState()->partitions().size()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": invalid partitionId in message: " << primaryAdv
                       << ", from: " << source->nodeDescription();
        return;  // RETURN
    }

    if (bmqp_ctrlmsg::PrimaryStatus::E_UNDEFINED == primaryAdv.status()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": received unexpected status in primary advisory: "
                       << primaryAdv
                       << ", from: " << source->nodeDescription();
        return;  // RETURN
    }

    const mqbc::ClusterStatePartitionInfo& pinfo = clusterState()->partition(
        primaryAdv.partitionId());

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(source);
    BSLS_ASSERT_SAFE(ns);

    if (d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
        if (pinfo.primaryNode() != source ||
            pinfo.primaryLeaseId() != primaryAdv.primaryLeaseId()) {
            BALL_LOG_WARN_BLOCK
            {
                BALL_LOG_OUTPUT_STREAM
                    << d_clusterData_p->identity().description()
                    << ": Partition [" << primaryAdv.partitionId()
                    << "]: received primary status advisory: " << primaryAdv
                    << " from: " << source->nodeDescription()
                    << ", but self perceived primary and its leaseId are"
                    << ": ["
                    << (pinfo.primaryNode()
                            ? pinfo.primaryNode()->nodeDescription()
                            : "** null **")
                    << ", " << pinfo.primaryLeaseId() << "].";
                if (pinfo.primaryNode()) {
                    BALL_LOG_OUTPUT_STREAM << " Ignoring advisory.";
                }
                else {
                    BALL_LOG_OUTPUT_STREAM
                        << d_clusterData_p->identity().description()
                        << " Partition [" << primaryAdv.partitionId()
                        << "]: buffering primary status advisory: "
                        << primaryAdv << " from " << source->nodeDescription()
                        << " since we have not received any information "
                           "regarding the true primary";

                    d_bufferedPrimaryStatusAdvisoryInfosVec
                        .at(primaryAdv.partitionId())
                        .emplace_back(primaryAdv, source);
                }
            }
            return;  // RETURN
        }
    }
    else {
        // TODO Remove `mqbi::ClusterStateManager::setPrimary()` when this code
        // is removed.

        // Self node has not heard from the leader until now.  We update the
        // ClusterState as well as forward the advisory to StorageMgr, but log
        // a warning.  This scenario is possible if self node has just come up,
        // and hasn't heard from the leader, but various primary nodes have
        // sent their status advisory messages to it.

        // TBD: Since we are updating cluster state based on a message from the
        // non-leader node, we are breaking the contract that only leader
        // issues writes to the cluster state.  This needs to be reviewed.  See
        // 'StorageMgr::processPrimaryStatusAdvisoryDispatched' as well.

        if (pinfo.primaryNode()) {
            if (pinfo.primaryLeaseId() > primaryAdv.primaryLeaseId()) {
                BALL_LOG_ERROR
                    << d_clusterData_p->identity().description()
                    << ": Partition [" << primaryAdv.partitionId()
                    << "]: received primary status advisory: " << primaryAdv
                    << " from perceived primary: " << source->nodeDescription()
                    << ", but with a lesser leaseId. Self perceived leaseId: "
                    << pinfo.primaryLeaseId() << ". Will ignore the advisory.";
                return;  // RETURN
            }
            else if (pinfo.primaryLeaseId() < primaryAdv.primaryLeaseId()) {
                BALL_LOG_WARN
                    << d_clusterData_p->identity().description()
                    << ": Partition [" << primaryAdv.partitionId()
                    << "]: received primary status advisory: " << primaryAdv
                    << " from perceived primary: " << source->nodeDescription()
                    << ", with a greater leaseId. Self perceived leaseId: "
                    << pinfo.primaryLeaseId()
                    << ". Will follow the advisory unconditionally.";
            }
            else if (pinfo.primaryNodeId() != source->nodeId()) {
                BSLS_ASSERT_SAFE(pinfo.primaryLeaseId() ==
                                 primaryAdv.primaryLeaseId());

                BALL_LOG_ERROR
                    << d_clusterData_p->identity().description()
                    << ": Partition [" << primaryAdv.partitionId()
                    << "]: received primary status advisory: " << primaryAdv
                    << " from: " << source->nodeDescription()
                    << ", but current primary is: "
                    << pinfo.primaryNode()->nodeDescription()
                    << ". Will ignore the advisory.";
                return;  // RETURN
            }
        }

        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << primaryAdv.partitionId()
                      << "]: received primary status advisory: " << primaryAdv
                      << ", from: " << source->nodeDescription()
                      << ", before receiving leader advisory. Current "
                      << "partition primary: "
                      << (pinfo.primaryNode()
                              ? pinfo.primaryNode()->nodeDescription()
                              : "** null **")
                      << ". Self node status: "
                      << d_clusterData_p->membership().selfNodeStatus();

        if (pinfo.primaryNodeId() == source->nodeId()) {
            // Self node is receiving primary status advisory the second time.

            BSLS_ASSERT_SAFE(pinfo.primaryLeaseId() ==
                             primaryAdv.primaryLeaseId());

            BSLS_ASSERT_SAFE(
                ns->isPrimaryForPartition(primaryAdv.partitionId()));
        }
        else {
            d_stateManager_mp->setPrimary(primaryAdv.partitionId(),
                                          primaryAdv.primaryLeaseId(),
                                          source);
        }
    }

    // In any case, update primary status and inform the storageMgr.

    // TBD: may need to review the order of invoking these routines.

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << primaryAdv.partitionId()
                  << "]: received primary status advisory: " << primaryAdv
                  << ", from: " << source->nodeDescription();

    BSLS_ASSERT_SAFE(ns->isPrimaryForPartition(primaryAdv.partitionId()));
    d_stateManager_mp->setPrimaryStatus(primaryAdv.partitionId(),
                                        primaryAdv.status());

    if (!d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
        d_storageManager_p->processPrimaryStatusAdvisory(primaryAdv, source);
    }
}

void ClusterOrchestrator::processStateNotification(
    const bmqp_ctrlmsg::ControlMessage& notification,
    mqbnet::ClusterNode*                notifier)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(notification.choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(notification.choice()
                         .clusterMessage()
                         .choice()
                         .isStateNotificationValue());
    BSLS_ASSERT_SAFE(notifier);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": Received state notification: " << notification
                  << ", from peer node '" << notifier->nodeDescription()
                  << "'.";

    if (d_clusterData_p->membership().selfNodeStatus() !=
        bmqp_ctrlmsg::NodeStatus::E_AVAILABLE) {
        // For now, no state notification msgs are processed if self is not
        // AVAILABLE.

        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Received state notification: " << notification
                      << ", from peer node '" << notifier->nodeDescription()
                      << "' but self node is not AVAILABLE. Current status ["
                      << d_clusterData_p->membership().selfNodeStatus()
                      << "]. Not responding at this time.";
        return;  // RETURN
    }

    const bmqp_ctrlmsg::StateNotification& stateNotification =
        notification.choice().clusterMessage().choice().stateNotification();
    switch (stateNotification.choice().selectionId()) {
    case bmqp_ctrlmsg::StateNotificationChoice::SELECTION_ID_LEADER_PASSIVE: {
        processLeaderPassiveNotification(stateNotification, notifier);
    } break;  // BREAK
    default: {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": Unexpected state notification: " << notification
                      << ", from peer node '" << notifier->nodeDescription()
                      << "'";
        BSLS_ASSERT_SAFE(
            stateNotification.choice().selectionId() !=
            bmqp_ctrlmsg::StateNotificationChoice ::SELECTION_ID_UNDEFINED);
        // We should never receive an 'UNDEFINED' message, but while
        // introducing new features, we may receive unknown messages.
    }
    }
}

void ClusterOrchestrator::processLeaderPassiveNotification(
    const bmqp_ctrlmsg::StateNotification& notification,
    mqbnet::ClusterNode*                   notifier)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(notification.choice().isLeaderPassiveValue());
    BSLS_ASSERT_SAFE(notifier);

    if (d_clusterConfig.clusterAttributes().isFSMWorkflow()) {
        BALL_LOG_ERROR
            << d_clusterData_p->identity().description()
            << ": In FSM mode, ignoring **deprecated** leader passive "
            << "notification: " << notification << ", from peer node '"
            << notifier->nodeDescription()
            << ".  This is deprecated because when a node transitions to "
            << "healed follower, it must already set leader status as ACTIVE.";
        return;  // RETURN
    }

    if (d_clusterData_p->electorInfo().electorState() !=
        mqbnet::ElectorState::e_LEADER) {
        // This node may have gone from leader to non-leader.
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Received leader passive notification: "
                      << notification << ", from peer node '"
                      << notifier->nodeDescription()
                      << "' but self is no longer the leader. Self's "
                      << "elector state: "
                      << d_clusterData_p->electorInfo().electorState()
                      << ". Not sending leader advisory at this time.";
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(d_clusterData_p->membership().selfNode()->nodeId() ==
                     d_clusterData_p->electorInfo().leaderNodeId());

    if (d_clusterData_p->electorInfo().leaderStatus() !=
        mqbc::ElectorInfoLeaderStatus::e_ACTIVE) {
        // This node is the leader, but not an *ACTIVE* leader. Once it turns
        // active, it will do some state-changing logic and then send a leader
        // advisory. So no need to do anything now.
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Received leader passive notification: "
                      << notification << ", from peer node '"
                      << notifier->nodeDescription()
                      << "' but self is not an *ACTIVE* leader. "
                      << "leaderStatus: "
                      << d_clusterData_p->electorInfo().leaderStatus()
                      << ". Not sending leader advisory at this time.";
        return;  // RETURN
    }

    if (d_clusterData_p->isSelfStopping()) {
        // This node is the ACTIVE leader, but is stopping.  So no need to do
        // anything now.
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": Received leader passive notification: "
                      << notification << ", from peer node '"
                      << notifier->nodeDescription()
                      << "', self is  *ACTIVE* leader, but self is stopping. "
                      << "Not sending leader advisory at this time.";
        return;  // RETURN
    }

    // Self is an ACTIVE leader - broadcast 'LeaaderAdvisory'
    d_stateManager_mp->sendClusterState(true,  // sendPartitionPrimaryInfo
                                        true,  // sendQueuesInfo
                                        0);
}

void ClusterOrchestrator::onRecoverySuccess()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(bmqp_ctrlmsg::NodeStatus::E_AVAILABLE ==
                     d_clusterData_p->membership().selfNodeStatus());

    // This routine is invoked by 'mqbblp::Cluster' when self node has
    // successfully recovered all partitions after startup, *and* has
    // transitioned to AVAILABLE.

    if (!d_clusterData_p->electorInfo().isSelfLeader()) {
        return;  // RETURN
    }

    if (mqbc::ElectorInfoLeaderStatus::e_PASSIVE !=
        d_clusterData_p->electorInfo().leaderStatus()) {
        return;  // RETURN
    }

    d_stateManager_mp->initiateLeaderSync(true);
}

void ClusterOrchestrator::validateClusterStateLedger()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    d_stateManager_mp->validateClusterStateLedger();
}

mqbi::ClusterErrorCode::Enum ClusterOrchestrator::updateAppIds(
    const bsl::shared_ptr<const bsl::vector<bsl::string> >& added,
    const bsl::shared_ptr<const bsl::vector<bsl::string> >& removed,
    const bsl::string&                                      domainName)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (d_cluster_p->isRaftEnabled()) {
        return d_clusterStateRaft_mp->updateAppIds(*added,
                                                   *removed,
                                                   domainName,
                                                   "");  // for all queues
    }

    return d_stateManager_mp->updateAppIds(*added,
                                           *removed,
                                           domainName,
                                           "");  // for all queues
}

void ClusterOrchestrator::onPartitionPrimaryStatus(int          partitionId,
                                                   int          status,
                                                   unsigned int primaryLeaseId)
{
    // exected by *ANY* thread

    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::onPartitionPrimaryStatusDispatched,
            this,
            partitionId,
            status,
            primaryLeaseId),
        d_cluster_p);
}

void ClusterOrchestrator::onPrimaryLeaseIdBelowWriteHead(
    int          partitionId,
    unsigned int primaryLeaseId,
    unsigned int writeHeadLeaseId)
{
    // executed by *ANY* thread

    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::onPrimaryLeaseIdBelowWriteHeadDispatched,
            this,
            partitionId,
            primaryLeaseId,
            writeHeadLeaseId),
        d_cluster_p);
}

void ClusterOrchestrator::onPrimaryLeaseIdBelowWriteHeadDispatched(
    int          partitionId,
    unsigned int primaryLeaseId,
    unsigned int writeHeadLeaseId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());
    BSLS_ASSERT_SAFE(primaryLeaseId < writeHeadLeaseId);
    BSLS_ASSERT_SAFE(0 <= partitionId);
    BSLS_ASSERT_SAFE(static_cast<size_t>(partitionId) <
                     clusterState()->partitions().size());

    if (d_clusterData_p->isSelfStopping()) {
        return;  // RETURN
    }

    mqbnet::ClusterNode* const selfNode =
        d_clusterData_p->membership().selfNode();
    const mqbc::ClusterStatePartitionInfo& pinfo = clusterState()->partition(
        partitionId);

    if (pinfo.primaryNode() != selfNode ||
        pinfo.primaryLeaseId() != primaryLeaseId) {
        // A later assignment replaced the one this primary sync ran for, and
        // starts its own primary sync.
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: ignoring the request for a leaseId above "
                      << writeHeadLeaseId << " because the assignment "
                      << "changed. LeaseId in request: " << primaryLeaseId
                      << ". Current primary: "
                      << (pinfo.primaryNode()
                              ? pinfo.primaryNode()->nodeDescription()
                              : "** null **")
                      << ", current leaseId: " << pinfo.primaryLeaseId();
        return;  // RETURN
    }

    if (!d_clusterData_p->electorInfo().isSelfActiveLeader()) {
        // Self cannot assign a higher leaseId.  Stop the node.  This is to
        // avoid self staying a passive primary (on a new leader,
        // 'ClusterUtil::assignPartitions' keeps an AVAILABLE primary and its
        // leaseId).
        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: primary sync pulled records with leaseId "
            << writeHeadLeaseId << ", above the assigned leaseId "
            << primaryLeaseId << ", and self is not the active leader."
            << BMQTSK_ALARMLOG_END;

        d_stateManager_mp->setPrimaryStatus(
            partitionId,
            bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE);

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }

    // Keep every other assignment, and give self this partition with a leaseId
    // above the pulled one.  The commit of the advisory starts another primary
    // sync ('StorageManager::setPrimaryForPartitionDispatched').
    bsl::vector<bmqp_ctrlmsg::PartitionPrimaryInfo> partitions;
    d_stateManager_mp->assignPartitions(&partitions);

    for (size_t i = 0; i < partitions.size(); ++i) {
        if (partitions[i].partitionId() == partitionId) {
            BSLS_ASSERT_SAFE(partitions[i].primaryNodeId() ==
                             selfNode->nodeId());
            partitions[i].primaryLeaseId() = writeHeadLeaseId + 1;
        }
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: leader (self) raises the leaseId of primary (self) "
                  << "from " << primaryLeaseId << " to "
                  << writeHeadLeaseId + 1 << ".";

    d_stateManager_mp->sendClusterState(true,   // sendPartitionPrimaryInfo
                                        false,  // sendQueuesInfo
                                        0,
                                        partitions);
}

void ClusterOrchestrator::onClusterRaftLeadership(int                 leaderId,
                                                  bsls::Types::Uint64 term,
                                                  bool haveCommit)
{
    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": onClusterRaftLeadership fired, leaderId: " << leaderId
                  << ", term: " << term << ", haveCommit: " << haveCommit;

    // Called by 'ClusterStateRaft' while it processes its output.  A propose
    // from 'onClusterRaftLeadershipDispatched' does not call this function
    // again in the same stack: 'ClusterStateRaft::dispatchOutput' processes
    // the output of that propose after the output in progress.
    onClusterRaftLeadershipDispatched(leaderId, term, haveCommit);
}

void ClusterOrchestrator::onPartitionRaftLeadership(int partitionId,
                                                    int leaderNodeId,
                                                    bsls::Types::Uint64 term,
                                                    bool haveCommit)
{
    // executed by the partition *DISPATCHER* thread

    dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::onPartitionRaftLeadershipDispatched,
            this,
            partitionId,
            leaderNodeId,
            term,
            haveCommit),
        d_cluster_p);
}

void ClusterOrchestrator::onPartitionRaftLeadershipDispatched(
    int                 partitionId,
    int                 leaderNodeId,
    bsls::Types::Uint64 term,
    bool                haveCommit)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId);
    BSLS_ASSERT_SAFE(static_cast<size_t>(partitionId) <
                     d_clusterState_p->partitions().size());

    BALL_LOG_INFO
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: onPartitionRaftLeadershipDispatched fired, "
        << "leaderNodeId: " << leaderNodeId << ", term: " << term
        << ", haveCommit: " << haveCommit
        << ", current [primaryNode, primaryLeaseId, primaryStatus]: ["
        << (d_clusterState_p->partition(partitionId).primaryNode()
                ? d_clusterState_p->partition(partitionId)
                      .primaryNode()
                      ->nodeDescription()
                : "** NULL **")
        << ", " << d_clusterState_p->partition(partitionId).primaryLeaseId()
        << ", " << d_clusterState_p->partition(partitionId).primaryStatus()
        << "]";

    if (d_clusterData_p->isSelfStopping()) {
        return;  // RETURN
    }

    const unsigned int leaseId = static_cast<unsigned int>(term);

    if (haveCommit) {
        // Not a leadership change: this node has applied the first sync point
        // under this leaseId.  The partition thread can queue this event
        // before the leadership event of the same leaseId, so return ahead of
        // the conversion and 'setPartitionPrimary' below.  This is to avoid
        // 'activatePartition' marking E_ACTIVE a primary whose leaseId
        // 'ClusterAvailability' does not have (and converting queues twice).
        availability().onSyncPointApplied(partitionId, leaseId);
        return;  // RETURN
    }

    // Self was this partition's primary and lost leadership, either to no
    // leader or to a new leader.
    mqbnet::ClusterNode* const selfNode =
        d_clusterData_p->membership().selfNode();

    if (d_clusterState_p->partition(partitionId).primaryNode() == selfNode &&
        leaderNodeId != selfNode->nodeId()) {
        BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);

        // 1. Drop the handles that peers opened on this node.  Each peer
        //    reopens its handles on the new primary.
        // 2. Drop them before converting.  Then the queue engine is rebuilt
        //    from the directly attached clients only, and the counts this
        //    node reports upstream come only from those clients.
        // 3. Both calls are dispatched to the partition's thread, the drops
        //    first.  Each release then runs while the queue is still local,
        //    so the release sends no close upstream.
        // 4. The partition stays inactive until 'onQueuesConvertedToRemote',
        //    dispatched to the partition's thread right after the conversion.
        //    This is to avoid 'restoreState' reopening the queues on the new
        //    primary before 'onConversionToRemoteDispatched' has set the
        //    counts of their handles (sending stale or empty counts).
        availability().onConversionToRemoteRequested(partitionId, leaseId);
        d_queueHelper.dropPeerHandles(partitionId);
        d_partitionRaftManager_mp->convertQueuesToRemote(partitionId);
        dispatcher()->execute(
            bdlf::BindUtil::bind(
                &ClusterOrchestrator::onQueuesConvertedToRemote,
                this,
                partitionId,
                leaseId),
            d_partitionRaftManager_mp->partition(partitionId));
    }

    if (mqbraft::RaftNode::k_INVALID_NODE_ID == leaderNodeId) {
        if (d_clusterState_p->partition(partitionId).primaryNodeSession()) {
            // Close the gate ('ClusterState::gatePrimary') until a new primary
            // is E_ACTIVE.
            //
            // Read before the calls below overwrite the entry.
            const unsigned int lastLeaseId =
                d_clusterState_p->partition(partitionId).primaryLeaseId();

            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: Raft reports no leader; marking primary "
                          << "PASSIVE.";
            d_clusterState_p->setPartitionPrimaryStatus(
                partitionId,
                bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE);

            // Buffer what this node's queues on this partition send upstream,
            // as when a primary goes down.  A primary that steps down keeps
            // its connections.  This is to avoid sending to the ex-primary
            // until a new primary is E_ACTIVE.
            d_queueHelper.afterPartitionPrimaryAssignment(
                partitionId,
                0,
                bmqp_ctrlmsg::PrimaryStatus::E_UNDEFINED);

            // Drop the recorded primary.  This is to avoid reading the node as
            // primary (reopening queues and serving open queue requests).
            //
            // The leaseId is kept: 'setPartitionPrimary' asserts the leaseId
            // never decreases.
            d_clusterState_p->setPartitionPrimary(partitionId,
                                                  lastLeaseId,
                                                  0);  // no primary

            // With no primary, each canceled open request waits in
            // 'QueueLiveState::d_pending' for the next primary.
            d_queueHelper.cancelOpenRequests(partitionId);
        }
        availability().onPartitionNoPrimary(partitionId);
        return;  // RETURN
    }

    mqbnet::ClusterNode* leaderNode =
        (leaderNodeId == d_clusterData_p->membership().selfNode()->nodeId())
            ? d_clusterData_p->membership().selfNode()
            : d_clusterData_p->membership().netCluster()->lookupNode(
                  leaderNodeId);
    if (0 == leaderNode) {
        BALL_LOG_WARN
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: Cluster leader node " << leaderNodeId
            << " is unknown; ignoring partition leadership notification.";
        return;  // RETURN
    }

    mqbc::ClusterNodeSession* ns =
        d_clusterData_p->membership().getClusterNodeSession(leaderNode);
    BSLS_ASSERT_SAFE(ns);

    const bool isLeaseIdChanged =
        d_clusterState_p->partition(partitionId).primaryLeaseId() != leaseId;

    // The primary stays E_PASSIVE until 'ClusterState::availability'
    // activates the partition ('mqbc::ClusterAvailability::evaluate').
    d_clusterState_p->setPartitionPrimary(partitionId, leaseId, ns);

    d_clusterState_p->setPartitionPrimaryStatus(
        partitionId,
        bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE);

    if (isLeaseIdChanged) {
        // The primary is E_PASSIVE, so each canceled open request waits in
        // 'QueueLiveState::d_pending' until 'restoreState' sends the request
        // to the new primary.  Cancel before 'onPartitionPrimary' can
        // activate the partition.  This is to avoid 'restoreState' running
        // with open requests in flight to the old primary.
        d_queueHelper.cancelOpenRequests(partitionId);
    }

    availability().onPartitionPrimary(partitionId,
                                      leaseId,
                                      leaderNode == selfNode);

    if (d_clusterStateRaft_mp->isLeader() &&
        leaseId > availability().appliedLeaseId(partitionId)) {
        // Propose the leaseId to the CSL.  Each node activates the partition
        // only after applying the leaseId.  This is to avoid conforming and
        // serving the partition ahead of the CSL entries proposed before the
        // 'PartitionPrimaryAdvisory'.
        bsl::vector<bmqp_ctrlmsg::PartitionPrimaryInfo> partitions(
            1,
            d_allocator_p);
        partitions[0].partitionId()    = partitionId;
        partitions[0].primaryNodeId()  = leaderNodeId;
        partitions[0].primaryLeaseId() = leaseId;
        proposeLeaseIds(partitions);
    }
}

void ClusterOrchestrator::onQueuesConvertedToRemote(int          partitionId,
                                                    unsigned int leaseId)
{
    // executed by the partition *DISPATCHER* thread

    dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::onQueuesConvertedToRemoteDispatched,
            this,
            partitionId,
            leaseId),
        d_cluster_p);
}

void ClusterOrchestrator::onQueuesConvertedToRemoteDispatched(
    int          partitionId,
    unsigned int leaseId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    availability().onQueuesConvertedToRemote(partitionId, leaseId);
}

void ClusterOrchestrator::onQueueStorageReady(int              partitionId,
                                              const bmqt::Uri& uri)
{
    // executed by the cluster *DISPATCHER* thread

    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    d_queueHelper.onStorageReady(partitionId, uri);
}

void ClusterOrchestrator::onClusterRaftLeadershipDispatched(
    int                 leaderId,
    bsls::Types::Uint64 term,
    bool                haveCommit)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

    mqbc::ElectorInfo& electorInfo = d_clusterData_p->electorInfo();

    // Take the CSL leader from 'ElectorInfo'
    // ('ClusterStateRaft::updateElectorInfo').  This is to avoid recording a
    // leader whose node 'updateElectorInfo' could not resolve.
    availability().onCslLeader(electorInfo.leaderNode() &&
                                   electorInfo.electorTerm() == term,
                               term);
    if (haveCommit) {
        availability().onLeaderAdvisoryApplied();
    }

    if (availability().isCslCaughtUp() && electorInfo.leaderNode() &&
        electorInfo.leaderNodeId() == leaderId &&
        electorInfo.electorTerm() == term &&
        mqbc::ElectorInfoLeaderStatus::e_ACTIVE !=
            electorInfo.leaderStatus()) {
        // 'e_ACTIVE' means the CSL state holds every committed entry.  Only
        // when 'ElectorInfo' still holds this leader and term: a later CSL
        // event has its own dispatch.
        electorInfo.setLeaderStatus(mqbc::ElectorInfoLeaderStatus::e_ACTIVE);
    }

    if (d_clusterData_p->isSelfStopping()) {
        return;  // RETURN (shutting down; do not activate partitions)
    }

    // A CSL event changes a fact every partition depends on: whether the CSL
    // state is caught up.
    availability().evaluate();
}

void ClusterOrchestrator::proposeLeaseIds(
    const bsl::vector<bmqp_ctrlmsg::PartitionPrimaryInfo>& partitions)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

    if (partitions.empty()) {
        return;  // RETURN
    }

    bmqp_ctrlmsg::ClusterMessage clusterMessage(d_allocator_p);
    clusterMessage.choice().makePartitionPrimaryAdvisory().partitions() =
        partitions;

    const int rc = d_clusterStateRaft_mp->propose(clusterMessage);
    if (0 != rc) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": failed to propose the leaseIds of "
                       << partitions.size()
                       << " partition(s) to the CSL, rc: " << rc;
    }
}

void ClusterOrchestrator::onAvailabilityTick()
{
    // executed by the *SCHEDULER* thread

    d_cluster_p->dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::onAvailabilityTickDispatched,
            this),
        d_cluster_p);
}

void ClusterOrchestrator::onAvailabilityTickDispatched()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (!d_isStarted || d_clusterData_p->isSelfStopping()) {
        return;  // RETURN
    }

    availability().tick();
}

void ClusterOrchestrator::transferPartitionLeadership(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);

    BALL_LOG_WARN << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: self is the primary "
                  << "and the partition is not active.  Transferring "
                  << "partition leadership.";

    const mqbnet::ClusterNode* self = d_clusterData_p->membership().selfNode();
    const mqbnet::Cluster::NodesList& nodes =
        d_clusterData_p->membership().netCluster()->nodes();

    mqbnet::Cluster::NodesList::const_iterator selfIt = nodes.begin();
    while (selfIt != nodes.end() && *selfIt != self) {
        ++selfIt;
    }
    if (selfIt == nodes.end()) {
        return;  // RETURN
    }

    // The first available node after self, wrapping around the list.
    mqbnet::Cluster::NodesList::const_iterator it = selfIt;
    for (++it;; ++it) {
        if (it == nodes.end()) {
            it = nodes.begin();
        }
        if (it == selfIt) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: no available node to transfer partition "
                          << "leadership to.";
            return;  // RETURN
        }
        if ((*it)->isAvailable()) {
            break;  // BREAK
        }
    }

    d_partitionRaftManager_mp->transferLeadership(partitionId,
                                                  (*it)->hostName());
}

void ClusterOrchestrator::activatePartition(int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);

    if (d_clusterState_p->isSelfPrimary(partitionId)) {
        // 1. After the CSL state and the partition are caught up.  This is to
        //    avoid 'conformToClusterState' missing a queue that the records
        //    inherited from earlier terms create (the queue has no storage
        //    until the records are applied).
        // 2. Before 'afterPartitionPrimaryAssignment', so the corrections
        //    reach the partition's thread ahead of any open request served
        //    after the activation.
        d_partitionRaftManager_mp->conformToClusterState(partitionId);
    }

    d_clusterState_p->setPartitionPrimaryStatus(
        partitionId,
        bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE);

    // Retries open and reopen requests buffered while this partition had no
    // E_ACTIVE primary, and points this partition's queues at the new
    // primary.  In legacy and FSM mode, 'd_stateManager_mp' makes this call
    // (see 'setAfterPartitionPrimaryAssignmentCb' in 'init').  Raft mode has
    // no 'd_stateManager_mp'.
    d_queueHelper.afterPartitionPrimaryAssignment(
        partitionId,
        d_clusterState_p->partition(partitionId).primaryNode(),
        bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE);
}

void ClusterOrchestrator::onAvailable()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": all partitions active. Transitioning to AVAILABLE.";

    transitionToAvailable();
}

void ClusterOrchestrator::processBufferedPrimaryStatusAdvisories(
    int partitionId)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_cluster_p->isRaftEnabled());

    BALL_LOG_INFO
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: " << "Processing "
        << d_bufferedPrimaryStatusAdvisoryInfosVec[partitionId].size()
        << " buffered primary status advisory.";

    const mqbc::ClusterStatePartitionInfo& pinfo = clusterState()->partition(
        partitionId);

    for (PrimaryStatusAdvisoryInfosCIter cit =
             d_bufferedPrimaryStatusAdvisoryInfosVec[partitionId].cbegin();
         cit != d_bufferedPrimaryStatusAdvisoryInfosVec[partitionId].cend();
         ++cit) {
        BSLS_ASSERT_SAFE(cit->first.partitionId() == partitionId);

        if (cit->second->nodeId() != pinfo.primaryNodeId() ||
            cit->first.primaryLeaseId() != pinfo.primaryLeaseId()) {
            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: " << "Ignoring primary status advisory "
                          << cit->first
                          << " because primary node or leaseId is invalid. "
                          << "Self-perceived [primary, leaseId] is: ["
                          << (pinfo.primaryNode()
                                  ? pinfo.primaryNode()->nodeDescription()
                                  : "** null **")
                          << "," << pinfo.primaryLeaseId() << "]";
            continue;  // CONTINUE
        }
        processPrimaryStatusAdvisoryImpl(cit->first, cit->second);
    }

    d_bufferedPrimaryStatusAdvisoryInfosVec[partitionId].clear();
}

int ClusterOrchestrator::processCommand(
    const mqbcmd::ClusterStateCommand& command,
    mqbcmd::ClusterResult*             result)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (command.isElectorValue()) {
        mqbcmd::ElectorResult electorResult;

        if (command.elector().isTransferLeadershipValue()) {
            return processTransferLeadership(
                result,
                command.elector().transferLeadership());  // RETURN
        }

        if (d_cluster_p->isRaftEnabled()) {
            // Raft mode: elector not used, respond with set/get values
            const mqbcmd::ElectorCommand& cmd = command.elector();
            if (cmd.isSetTunableValue()) {
                const mqbcmd::SetTunable& tunable = cmd.setTunable();
                if (bdlb::StringRefUtil::areEqualCaseless(tunable.name(),
                                                          "QUORUM")) {
                    const bsls::Types::Int64 quorumValue =
                        tunable.value().theInteger();

                    // Raft has no per-node quorum.  Tests set QUORUM to make
                    // this node lead (1) or to exclude it (more than a
                    // majority).  Map the value to an 'ElectionMode'.
                    const int nodeCount = static_cast<int>(
                        d_clusterData_p->membership()
                            .netCluster()
                            ->nodes()
                            .size());
                    const int majority = nodeCount / 2 + 1;

                    mqbraft::ElectionMode::Enum mode =
                        mqbraft::ElectionMode::e_NORMAL;
                    if (quorumValue <= 1) {
                        mode = mqbraft::ElectionMode::e_FORCE;
                    }
                    else if (quorumValue > majority) {
                        mode = mqbraft::ElectionMode::e_NEVER;
                    }

                    // Partitions get 'e_NORMAL' in place of 'e_FORCE'.  A
                    // partition primary is pinned by 'e_NEVER' on the other
                    // nodes, which leaves one eligible node.  This is to avoid
                    // a node forced as CSL leader (e.g. in
                    // test_strong_consistency) starting elections on
                    // partitions it should not lead.  'e_NORMAL' also clears
                    // an earlier 'e_NEVER'.
                    d_clusterStateRaft_mp->setElectionMode(mode);

                    const mqbraft::ElectionMode::Enum partitionMode =
                        (mode == mqbraft::ElectionMode::e_FORCE)
                            ? mqbraft::ElectionMode::e_NORMAL
                            : mode;
                    if (d_partitionRaftManager_mp) {
                        d_partitionRaftManager_mp->setElectionMode(
                            partitionMode);
                    }

                    mqbcmd::TunableConfirmation& tc =
                        electorResult.makeTunableConfirmation();
                    tc.name() = "Quorum";
                    tc.oldValue().makeTheInteger(quorumValue);
                    tc.newValue().makeTheInteger(quorumValue);
                }
            }
            else if (cmd.isGetTunableValue()) {
                const bsl::string& tunableName = cmd.getTunable().name();
                if (bdlb::StringRefUtil::areEqualCaseless(tunableName,
                                                          "QUORUM")) {
                    mqbcmd::Tunable& tunable = electorResult.makeTunable();
                    tunable.name()           = "Quorum";
                    tunable.value().makeTheInteger(
                        d_clusterStateRaft_mp->quorum());
                }
                else {
                    bmqu::MemOutStream output;
                    output << "Unsupported tunable '" << tunableName
                           << "': Issue the "
                           << "LIST_TUNABLES command for the list of "
                              "supported tunables.";
                    electorResult.makeError();
                    electorResult.error().message() = output.str();
                    result->makeElectorResult(electorResult);
                    return -1;  // RETURN
                }
            }
            else {
                // isListTunablesValue
                mqbcmd::Tunables& tunables = electorResult.makeTunables();
                tunables.tunables().resize(1);
                tunables.tunables()[0].name() = "QUORUM";
                tunables.tunables()[0].value().makeTheInteger(
                    d_clusterStateRaft_mp->quorum());
                tunables.tunables()[0].description() =
                    "non-negative integer count of the number of"
                    " peers required to have consensus";
            }
            result->makeElectorResult(electorResult);
            return 0;  // RETURN
        }

        BSLS_ASSERT_SAFE(d_elector_mp);

        int rc = d_elector_mp->processCommand(&electorResult,
                                              command.elector());

        if (electorResult.isErrorValue()) {
            result->makeError(electorResult.error());
        }
        else {
            result->makeElectorResult(electorResult);
        }
        return rc;  // RETURN
    }

    bmqu::MemOutStream os;
    os << "Unknown command '" << command << "'";
    mqbcmd::Error& error = result->makeError();
    error.message()      = os.str();
    return -1;
}

int ClusterOrchestrator::processTransferLeadership(
    mqbcmd::ClusterResult* result,
    const bsl::string&     targetName)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    mqbnet::ClusterNode* target = mqbnet::ClusterUtil::lookupNodeByHostName(
        d_clusterData_p->membership().netCluster(),
        targetName);
    if (!target) {
        bmqu::MemOutStream os;
        os << "Unknown node '" << targetName << "'";
        result->makeError().message() = os.str();
        return -1;  // RETURN
    }

    if (d_cluster_p->isRaftEnabled()) {
        BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

        const int rc = d_clusterStateRaft_mp->transferLeadership(
            target->nodeId());
        if (rc != 0) {
            bmqu::MemOutStream os;
            os << "Transfer leadership to '" << targetName << "' rejected: ";
            if (rc == mqbraft::ClusterStateRaft::k_TRANSFER_UNKNOWN_TARGET) {
                os << "that node is not a peer of this cluster's Raft group.";
            }
            else {
                os << "this node is not the leader.";
            }
            result->makeError().message() = os.str();
            return rc;  // RETURN
        }

        // Initiated only; the caller waits for the target to take over.
        result->makeSuccess();
        return 0;  // RETURN
    }

    // Legacy has no leadership transfer: succeed only if the requested state
    // already holds, i.e. self is the leader and is itself the target.
    if (!d_clusterData_p->electorInfo().isSelfLeader()) {
        result->makeError().message() =
            "Transfer leadership rejected: this node is not the leader.";
        return -1;  // RETURN
    }

    if (target != d_clusterData_p->membership().netCluster()->selfNode()) {
        bmqu::MemOutStream os;
        os << "Transfer leadership rejected: legacy cannot move leadership; "
           << "target '" << targetName << "' is not self.";
        result->makeError().message() = os.str();
        return -1;  // RETURN
    }

    result->makeSuccess();
    return 0;
}

void ClusterOrchestrator::processRaftClusterEvent(const bmqp::Event&   event,
                                                  mqbnet::ClusterNode* source)
{
    // executed by the *IO* thread
    dispatcher()->execute(
        bdlf::BindUtil::bind(
            &ClusterOrchestrator::processRaftClusterEventDispatched,
            this,
            event.sharedBlob(),
            source),
        d_cluster_p);
}

void ClusterOrchestrator::processRaftClusterEventDispatched(
    const bsl::shared_ptr<const bdlbb::Blob>& blob,
    mqbnet::ClusterNode*                      source)
{
    // executed by the cluster *DISPATCHER* thread
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

    d_clusterStateRaft_mp->onRaftEvent(*blob, source);
}

void ClusterOrchestrator::processRaftPartitionEvent(
    const bmqp::Event&   event,
    mqbnet::ClusterNode* source)
{
    // executed by the *IO* thread
    BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);

    d_partitionRaftManager_mp->onRaftPartitionEvent(event.sharedBlob(),
                                                    source);
}

void ClusterOrchestrator::processRaftSnapshotEvent(const bmqp::Event&   event,
                                                   mqbnet::ClusterNode* source)
{
    // executed by the *IO* thread
    BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);

    // The CSL Raft group shares this event type with the partitions.  The
    // file type tells them apart.
    bmqu::BlobPosition position;
    if (0 != bmqu::BlobUtil::findOffsetSafe(&position,
                                            *event.blob(),
                                            sizeof(bmqp::EventHeader))) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": Failed to locate SnapshotChunkHeader in "
                       << "e_RAFT_SNAPSHOT event from "
                       << source->nodeDescription();
        return;  // RETURN
    }

    bmqu::BlobObjectProxy<bmqp::SnapshotChunkHeader> hdr(event.blob(),
                                                         position,
                                                         true,    // read
                                                         false);  // write
    if (!hdr.isSet()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": Failed to read SnapshotChunkHeader in "
                       << "e_RAFT_SNAPSHOT event from "
                       << source->nodeDescription();
        return;  // RETURN
    }

    const unsigned int fileType = hdr->fileType();
    hdr.reset();

    if (bmqp::SnapshotChunkHeader::k_FILE_TYPE_CSL == fileType) {
        BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

        dispatcher()->execute(
            bdlf::BindUtil::bind(
                &ClusterOrchestrator::processRaftCslSnapshotDispatched,
                this,
                event.sharedBlob(),
                source),
            d_cluster_p);
        return;  // RETURN
    }

    if (bmqp::SnapshotChunkHeader::k_FILE_TYPE_DATA != fileType &&
        bmqp::SnapshotChunkHeader::k_FILE_TYPE_QLIST != fileType &&
        bmqp::SnapshotChunkHeader::k_FILE_TYPE_JOURNAL != fileType) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << ": Unknown file type [" << fileType
                       << "] in e_RAFT_SNAPSHOT event from "
                       << source->nodeDescription();
        return;  // RETURN
    }

    d_partitionRaftManager_mp->appendSnapshotChunk(event.sharedBlob(), source);
}

void ClusterOrchestrator::processRaftCslSnapshotDispatched(
    const bsl::shared_ptr<const bdlbb::Blob>& blob,
    mqbnet::ClusterNode*                      source)
{
    // executed by the cluster *DISPATCHER* thread
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

    d_clusterStateRaft_mp->applySnapshotChunk(*blob, source);
}

void ClusterOrchestrator::processRaftControlMessage(
    const bmqp_ctrlmsg::RaftMessage& message,
    mqbnet::ClusterNode*             source)
{
    // executed by an *IO* thread

    if (message.partitionId() == 0) {
        // CSL Raft: 'ClusterStateRaft' is only safe to use on the cluster
        // dispatcher thread.
        BSLS_ASSERT_SAFE(d_clusterStateRaft_mp);

        dispatcher()->execute(
            bdlf::BindUtil::bind(
                &mqbraft::ClusterStateRaft::onRaftControlMessage,
                d_clusterStateRaft_mp.get(),
                message,
                source),
            d_cluster_p);
    }
    else {
        // Partition Raft: the message's 'partitionId' is the partition's id
        // plus 1, because 0 is the CSL.  'PartitionRaftManager' dispatches the
        // message to the partition's thread.
        BSLS_ASSERT_SAFE(d_partitionRaftManager_mp);
        d_partitionRaftManager_mp->onRaftControlMessage(message,
                                                        message.partitionId() -
                                                            1,
                                                        source);
    }
}

mqbraft::ClusterStateRaft* ClusterOrchestrator::clusterStateRaft()
{
    return d_clusterStateRaft_mp.get();
}

mqbi::StorageProvider* ClusterOrchestrator::storageProvider()
{
    if (d_partitionRaftManager_mp) {
        return d_partitionRaftManager_mp.get();
    }
    return d_storageManager_p;
}

}  // close package namespace
}  // close enterprise namespace
