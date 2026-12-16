// Copyright 2025-2026 Bloomberg Finance L.P.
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

// mqbraft_partitionraftmanager.h -*-C++-*-
#ifndef INCLUDED_MQBRAFT_PARTITIONRAFTMANAGER
#define INCLUDED_MQBRAFT_PARTITIONRAFTMANAGER

//@PURPOSE: Provide a container that owns N PartitionRaft instances, manages
// per-partition queue storages, and routes events by partition ID.
//
//@CLASSES:
//  mqbraft::PartitionRaftManager: Container for per-partition Raft groups.
//
//@DESCRIPTION: This component owns one 'PartitionRaft' per partition, creates
// and owns FileStores, manages per-partition queue storage maps (via the
// inherited 'mqbc::storageMonitor'), routes incoming 'e_RAFT_PARTITION'
// events and Raft control messages to the correct instance by partition ID,
// and manages the start/stop lifecycle.  Replaces 'StorageManager' in Raft
// mode. Owned by 'ClusterOrchestrator'.
//
/// Threading
///----------
// 'start()' and 'stop()' are called from the cluster dispatcher thread.
// Callbacks ('recoveredQueuesCb', 'queueCreationCb', 'queueDeletionCb') are
// executed on the partition dispatcher thread.
// Event routing methods dispatch to the appropriate partition thread via the
// target PartitionRaft.

// MQB
#include <mqbc_clusterdata.h>
#include <mqbc_storageutil.h>
#include <mqbcfg_messages.h>
#include <mqbi_storagemanager.h>
#include <mqbraft_partitionraft.h>
#include <mqbs_datastore.h>

// BMQ
#include <bmqp_ctrlmsg_messages.h>

// BDE
#include <bmqma_countingallocatorstore.h>

#include <ball_log.h>
#include <bdlbb_blob.h>
#include <bdlmt_eventscheduler.h>
#include <bdlmt_fixedthreadpool.h>
#include <bsl_functional.h>
#include <bsl_memory.h>
#include <bsl_unordered_set.h>
#include <bsl_vector.h>
#include <bslma_allocator.h>
#include <bslma_managedptr.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bslmt_mutex.h>
#include <bsls_atomic.h>

namespace BloombergLP {

namespace mqbi {
class Cluster;
class Dispatcher;
class DomainFactory;
}

namespace mqbc {
class ClusterState;
}

namespace mqbnet {
class ClusterNode;
}

namespace mqbraft {

// ===========================
// class PartitionRaftManager
// ===========================

class PartitionRaftManager : public mqbi::StorageProvider,
                             public mqbc::StorageMonitor {
  public:
    // TYPES

    /// Callback forwarded to each `PartitionRaft` to signal Raft leadership
    /// changes (see `PartitionRaft::PartitionLeadershipCb`).
    typedef PartitionRaft::PartitionLeadershipCb PartitionLeadershipCb;

  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBRAFT.PARTITIONRAFTMANAGER");

    // TYPES
    typedef bsl::vector<bslma::ManagedPtr<PartitionRaft> > PartitionRafts;
    typedef mqbs::DataStoreConfig::QueueKeyInfoMap         QueueKeyInfoMap;

    // TYPES (private)
    typedef bsl::shared_ptr<mqbs::FileStore> FileStoreSp;
    typedef bsl::vector<FileStoreSp>         FileStores;

    // DATA

    /// Allocator store used to hand out named sub-allocators (e.g. one per
    /// partition, for its 'FileStore') -- see
    /// 'assignPartitionDispatcherThreads'. Declared (and thus destroyed) after
    /// 'd_partitionRafts'/'d_fileStores' below: those 'FileStore's are
    /// placement-new'd with allocators obtained from this store, so this must
    /// outlive them.  Members are destroyed in reverse declaration order, so
    /// declaring it *first* here is what makes it destroyed *last*.
    bmqma::CountingAllocatorStore    d_allocators;
    mqbc::ClusterData*               d_clusterData_p;
    mqbi::Cluster*                   d_cluster_p;
    mqbi::DomainFactory*             d_domainFactory_p;
    mqbc::ClusterState*              d_clusterState_p;
    const mqbcfg::ClusterDefinition& d_clusterConfig;

    /// Replication factor used to configure `FileStores`.  Atomic because
    /// `processCommand` reads and writes it off the cluster dispatcher; see
    /// `mqbc::StorageManager::d_replicationFactor`.
    bsls::AtomicInt d_replicationFactor;

    /// `true` between `start` and `stop`.  Atomic because `processCommand`
    /// reads it on the admin thread to order its reads of `d_partitionRafts`
    /// after `start` has loaded them; see
    /// `mqbc::StorageManager::d_isStarted`.
    bsls::AtomicBool d_isStarted;

    PartitionLeadershipCb d_leadershipCb;
    bslma::Allocator*     d_allocator_p;

    /// Must be declared after 'd_allocators' (see above) so it is destroyed
    /// first, before the allocators its 'FileStore's depend on are gone.
    PartitionRafts d_partitionRafts;
    FileStores     d_fileStores;

    bdlmt::FixedThreadPool d_miscWorkThreadPool;

    /// Recurring event that periodically drives TTL message GC across all
    /// partitions (legacy's equivalent lives in 'mqbc::StorageManager').
    bdlmt::EventScheduler::RecurringEventHandle d_gcMessagesEventHandle;

    // NOT IMPLEMENTED
    PartitionRaftManager(const PartitionRaftManager&);
    PartitionRaftManager& operator=(const PartitionRaftManager&);

    // PRIVATE MANIPULATORS

    /// Callback invoked by FileStore after recovering queues from the
    /// journal for the specified 'partitionId'.
    void recoveredQueuesCb(int                    partitionId,
                           const QueueKeyInfoMap* queueKeyInfoMap);

    /// Callback invoked by FileStore when a queue creation record is
    /// replicated to this node for the specified 'partitionId'.
    void queueCreationCb(int                            partitionId,
                         const bmqt::Uri&               uri,
                         const mqbu::StorageKey&        queueKey,
                         const mqbi::Storage::AppInfos& appIdKeyPairs,
                         bool                           isNewQueue);

    /// Callback invoked by FileStore when a queue deletion record is
    /// replicated to this node for the specified 'partitionId'.
    void queueDeletionCb(int                     partitionId,
                         const bmqt::Uri&        uri,
                         const mqbu::StorageKey& queueKey,
                         const mqbu::StorageKey& appKey);

    /// Executed by the partition *DISPATCHER* thread for the specified
    /// 'partitionId'.
    void unregisterQueueDispatched(int partitionId, const bmqt::Uri& uri);

    /// Enqueue a TTL message-GC pass on every partition's dispatcher thread.
    /// Invoked periodically by 'd_gcMessagesEventHandle' from the scheduler
    /// thread; only the partition's Raft leader actually GCs (the FileStore's
    /// '!d_isPrimary' guard), and expired-message deletions replicate via the
    /// Raft log.
    void gcExpiredMessages();

    bool validate(unsigned int partitionId) const;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(PartitionRaftManager,
                                   bslma::UsesBslmaAllocator)

    // CREATORS
    PartitionRaftManager(mqbc::ClusterData*               clusterData,
                         mqbi::Cluster*                   cluster,
                         mqbi::DomainFactory*             domainFactory,
                         mqbc::ClusterState*              clusterState,
                         const mqbcfg::ClusterDefinition& clusterConfig,
                         const PartitionLeadershipCb&     leadershipCb,
                         bslma::Allocator*                allocator = 0);

    ~PartitionRaftManager() BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS

    /// Create FileStores, assign dispatcher threads, create and start all
    /// partition Raft groups.  Return 0 on success.
    int start(bsl::ostream& errorDescription) BSLS_KEYWORD_OVERRIDE;

    /// Stop all partition Raft groups.
    void stop() BSLS_KEYWORD_OVERRIDE;

    /// Executed by any thread.
    void processShutdownEvent() BSLS_KEYWORD_OVERRIDE;

    /// Return true if every partition reported `PartitionRaft::canShutdown`,
    /// and request a recomputation from those which did not, hopping to each
    /// partition's dispatcher thread.
    ///
    /// THREAD: Called from the cluster dispatcher thread.
    bool canShutdown() BSLS_KEYWORD_OVERRIDE;

    /// Route an incoming binary Raft event (e_RAFT_PARTITION) from the
    /// specified 'source' to the correct PartitionRaft, and to the handler
    /// for its message type, by reading the RaftHeader.
    void onRaftPartitionEvent(const bsl::shared_ptr<const bdlbb::Blob>& blob,
                              mqbnet::ClusterNode* source);

    /// Route an incoming snapshot chunk event (e_RAFT_SNAPSHOT) from the
    /// specified 'source' to the correct PartitionRaft by extracting the
    /// partition ID from the SnapshotChunkHeader.
    void appendSnapshotChunk(const bsl::shared_ptr<const bdlbb::Blob>& blob,
                             mqbnet::ClusterNode*                      source);

    /// Route an incoming Raft control message for the specified
    /// 'partitionId' from the specified 'source' to the correct
    /// PartitionRaft.
    void onRaftControlMessage(const bmqp_ctrlmsg::RaftMessage& message,
                              int                              partitionId,
                              mqbnet::ClusterNode*             source);

    // StorageProvider OVERRIDES

    /// Register a queue with the specified `uri`, `queueKey` and
    /// `partitionId`, having the specified `appIdKeyPairs`, and belonging
    /// to the specified `domain`.  If the storage with `uri` on
    /// `partitionId` has another queueKey (an earlier queue with this URI),
    /// return false, and ask for the deletion of that storage if that storage
    /// is empty.
    ///
    /// THREAD: Executed by the Client's dispatcher thread.
    bool registerQueue(const bmqt::Uri&        uri,
                       const mqbu::StorageKey& queueKey,
                       int                     partitionId,
                       const AppInfos&         appIdKeyPairs,
                       mqbi::Domain*           domain) BSLS_KEYWORD_OVERRIDE;

    /// Synchronously unregister the queue with the specified `uri` from the
    /// specified `partitionId`.  Behavior is undefined unless this routine
    /// is invoked from the cluster dispatcher thread.
    ///
    /// THREAD: Executed by the Client's dispatcher thread.
    void unregisterQueue(const bmqt::Uri& uri,
                         int              partitionId) BSLS_KEYWORD_OVERRIDE;

    /// Configure the fanout queue having specified `uri` and assigned to
    /// the specified `partitionId` to have the specified `addedIdKeyPairs`
    /// appId/appKey pairs added and `removedIdKeyPairs` appId/appKey pairs
    /// removed.  Return zero on success, and non-zero value otherwise.
    /// Behavior is undefined unless this function is invoked at the primary
    /// node.  Behavior is also undefined unless the queue is configured in
    /// fanout mode.
    ///
    /// THREAD: Executed by the Queue's dispatcher thread.
    int updateQueuePrimary(const bmqt::Uri& uri,
                           int              partitionId,
                           const AppInfos&  addedIdKeyPairs,
                           const AppInfos&  removedIdKeyPairs)
        BSLS_KEYWORD_OVERRIDE;

    int configureStorage(bsl::ostream&                   errorDescription,
                         bsl::shared_ptr<mqbi::Storage>* out,
                         const bmqt::Uri&                uri,
                         const mqbu::StorageKey&         queueKey,
                         int                             partitionId,
                         const bsls::Types::Int64        messageTtl,
                         const int                       maxDeliveryAttempts,
                         const mqbconfm::StorageDefinition& storageDef)
        BSLS_KEYWORD_OVERRIDE;

    /// Process the specified storage `command`, and load the outcome in the
    /// specified `result`.  This function can be invoked from any thread,
    /// and will block until the potentially asynchronous operation is
    /// complete.
    void processCommand(mqbcmd::StorageResult*        result,
                        const mqbcmd::StorageCommand& command)
        BSLS_KEYWORD_OVERRIDE;

    /// Purge the queues on a given domain.
    int
    purgeQueueOnDomain(mqbcmd::StorageResult* result,
                       const bsl::string& domainName) BSLS_KEYWORD_OVERRIDE;

    /// Return the dispatcher client whose thread owns the specified
    /// `partitionId`.  This is the partition's `FileStore`: the
    /// `PartitionRaft` driving it is not a dispatcher client of its own, it
    /// runs on the `FileStore`'s thread.
    mqbi::DispatcherClient* partition(int partitionId) BSLS_KEYWORD_OVERRIDE;

    /// Return the record store driving the specified `partitionId`.
    mqbs::RecordStore* recordStore(int partitionId) BSLS_KEYWORD_OVERRIDE;

    // ACCESSORS

    /// Return the processor handle in charge of the specified
    /// `partitionId`.  The behavior is undefined if `partitionId` does not
    /// represent a valid partition id.
    mqbi::Dispatcher::ProcessorHandle
    processorForPartition(int partitionId) const BSLS_KEYWORD_OVERRIDE;

    /// Return true if the queue having specified `uri` and assigned to the
    /// specified `partitionId` has no messages, false in any other case.
    /// Behavior is undefined unless this routine is invoked from cluster
    /// dispatcher thread.
    bool isStorageEmpty(const bmqt::Uri& uri,
                        int partitionId) const BSLS_KEYWORD_OVERRIDE;

    /// Return true if the queue having the specified `uri` and assigned to
    /// the specified `partitionId` has a registered storage.
    bool hasStorage(const bmqt::Uri& uri,
                    int              partitionId) const BSLS_KEYWORD_OVERRIDE;

    /// Load into the specified `out` the set of appIds registered on the
    /// storage for the queue having the specified `uri` and assigned to the
    /// specified `partitionId`, returning true; return false if no such
    /// storage exists.
    bool loadAppIds(bsl::unordered_set<bsl::string>* out,
                    const bmqt::Uri&                 uri,
                    int partitionId) const BSLS_KEYWORD_OVERRIDE;

    /// Return true: this manager drives Raft-replicated partitions.  Used to
    /// assert that legacy-only `FileStore` methods are never invoked on a Raft
    /// partition.
    bool isRaft() const BSLS_KEYWORD_OVERRIDE;

    /// Make the journal of the specified `partitionId` say what the cluster
    /// state says: write the creation of a queue the journal does not have,
    /// the addition or deletion of the apps they differ on, and the deletion
    /// of a queue the cluster state no longer has.  The writes are dispatched
    /// to the partition's thread.  Call this on the leader once the CSL state
    /// is caught up and the leader has applied its become-leader sync point,
    /// which applies the records inherited from earlier terms.  This is to
    /// avoid missing a queue those records create.  A queue that still holds
    /// messages is left for a later leadership, once TTL has emptied the
    /// queue.
    ///
    /// THREAD: Executed by the *CLUSTER DISPATCHER* thread.
    void conformToClusterState(unsigned int partitionId);

    /// Convert the queues of the specified `partitionId` to remote, self no
    /// longer leading it, and hand the writes held since the stepdown to
    /// them.  Hops to the partition's dispatcher thread, which is also its
    /// queues', so it runs after any handle drop the caller scheduled first.
    ///
    /// THREAD: May be called from the cluster dispatcher thread.
    void convertQueuesToRemote(int partitionId);

    /// Transfer partition Raft leadership of the specified `partitionId` to
    /// the node with the specified `targetHostName`
    /// (`PartitionRaft::transferLeadership`), on the partition's dispatcher
    /// thread.
    ///
    /// THREAD: May be called from the cluster dispatcher thread.
    void transferLeadership(int                partitionId,
                            const bsl::string& targetHostName);

    /// Called when a peer node has announced it is stopping ('StopRequest' or
    /// 'NodeStatusAdvisory{E_STOPPING}').  For every partition this node
    /// leads, propose one more sync point (a no-op on partitions this node
    /// doesn't lead) -- mirroring legacy's
    /// 'StorageManager::processReplicaStatusAdvisory' ->
    /// 'forceIssueAdvisoryAndSyncPt', which force-issues a sync point for the
    /// same reason: the stopping peer is still connected at this point (this
    /// notification fires before it tears down its channel), so the resulting
    /// 'AppendEntries' reaches it and gives its own journal a fresh
    /// legacy-recognizable checkpoint before it goes down, instead of relying
    /// solely on the become-leader sync point from potentially long ago.
    /// The specified `peerId` is the stopping node.  Each partition holds a
    /// copy of the specified `stopContext` until the stopping node has its
    /// sync point (see 'PartitionRaft::onPeerNodeStopping').
    ///
    /// THREAD: Called from the cluster dispatcher thread.
    void
    onPeerNodeStopping(int                                     peerId,
                       const PartitionRaft::StopContextHolder& stopContext);

    /// Set the leadership-eligibility override to the specified `mode` (see
    /// `RaftNode::setElectionMode`) on every partition Raft group, hopping to
    /// each partition's dispatcher thread.  Used to reproduce the legacy
    /// per-node `set_quorum` primary-pinning knob.
    ///
    /// THREAD: Called from the cluster dispatcher thread.
    void setElectionMode(ElectionMode::Enum mode);
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

inline mqbi::DispatcherClient* PartitionRaftManager::partition(int partitionId)
{
    // executed by *ANY* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    return d_fileStores[partitionId].get();
}

inline mqbs::RecordStore* PartitionRaftManager::recordStore(int partitionId)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitionRafts.size()));

    return d_partitionRafts[partitionId].get();
}

inline bool PartitionRaftManager::validate(unsigned int partitionId) const
{
    if (partitionId >= d_partitionRafts.size()) {
        BALL_LOG_ERROR << "e_RAFT_PARTITION event with invalid partitionId "
                       << partitionId;
        return false;
    }

    if (!d_partitionRafts[partitionId]) {
        BALL_LOG_ERROR << "PartitionRaft not started for partition "
                       << partitionId;
        return false;
    }
    return true;
}

}  // close package namespace
}  // close enterprise namespace

#endif
