// Copyright 2020-2023 Bloomberg Finance L.P.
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

#include <ball_log.h>
#include <ball_logthrottle.h>
#include <bsls_assert.h>
#include <mqbc_storagemanager.h>

#include <mqbscm_version.h>
// MQB
#include <mqbc_clusterutil.h>
#include <mqbc_recoverymanager.h>
#include <mqbcmd_messages.h>
#include <mqbevt_dispatcherevent.h>
#include <mqbevt_storageevent.h>
#include <mqbi_storage.h>
#include <mqbnet_cluster.h>
#include <mqbs_filestoreprintutil.h>
#include <mqbs_storageprintutil.h>
#include <mqbu_exit.h>

// BMQ
#include <bmqp_protocol.h>
#include <bmqp_storagemessageiterator.h>

#include <bmqtsk_alarmlog.h>
#include <bmqu_blob.h>
#include <bmqu_blobobjectproxy.h>
#include <bmqu_memoutstream.h>
#include <bmqu_printutil.h>
#include <bmqu_time.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlf_bind.h>
#include <bdlf_memfn.h>
#include <bdlf_placeholder.h>
#include <bsl_algorithm.h>
#include <bsl_queue.h>
#include <bsla_annotations.h>
#include <bslmt_once.h>
#include <bsls_performancehint.h>

namespace BloombergLP {
namespace mqbc {

namespace {

const int k_MAX_INSTANT_MESSAGES = 10;
// Maximum messages logged with throttling in a short period of time.

const bsls::Types::Int64 k_NS_PER_MESSAGE =
    bdlt::TimeUnitRatio::k_NANOSECONDS_PER_MINUTE / k_MAX_INSTANT_MESSAGES;
// Time interval between messages logged with throttling.

#define BMQ_LOGTHROTTLE_WARN                                                  \
    BALL_LOGTHROTTLE_WARN(k_MAX_INSTANT_MESSAGES, k_NS_PER_MESSAGE)           \
        << "[THROTTLED] "

const int k_GC_MESSAGES_INTERVAL_SECONDS = 5;

bool isPrimaryActive(const mqbi::StorageManager_PartitionInfo& pinfo)
{
    return pinfo.primaryStatus() == bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE;
}

/// @brief Get the name of a ReplicaDataRequest flavor, as used in logs.
///
/// @param dataType The type of the replica data request.
/// @returns `"Pull"`, `"Push"` or `"Drop"`, or `"Unknown"` if `dataType` is
/// not one of those.
const char*
replicaDataRequestName(bmqp_ctrlmsg::ReplicaDataType::Value dataType)
{
    switch (dataType) {
    case bmqp_ctrlmsg::ReplicaDataType::E_PULL: return "Pull";
    case bmqp_ctrlmsg::ReplicaDataType::E_PUSH: return "Push";
    case bmqp_ctrlmsg::ReplicaDataType::E_DROP: return "Drop";
    case bmqp_ctrlmsg::ReplicaDataType::E_UNKNOWN: BSLA_FALLTHROUGH;
    default: return "Unknown";
    }
}

}  // close unnamed namespace

// ----------------------------
// class StorageManagerIterator
// ----------------------------

StorageManagerIterator::~StorageManagerIterator()
{
    d_lock_p->unlock();  // UNLOCK
}

// --------------------
// class StorageManager
// --------------------

// PRIVATE MANIPULATORS
void StorageManager::startRecoveryCb(int partitionId)
{
    // executed by *QUEUE_DISPATCHER* thread with the specified 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_recoveryManager_mp);

    BALL_LOG_INFO_BLOCK
    {
        StorageUtil::printRecoveryPhaseOneBanner(
            BALL_LOG_OUTPUT_STREAM,
            d_clusterData_p->identity().description(),
            partitionId);
    }

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping partition recovery.";
        return;  // RETURN
    }

    d_recoveryStartTimes[partitionId] = bmqu::Time::highResolutionTimer();
}

void StorageManager::shutdownCb(int partitionId, bslmt::Latch* latch)
{
    // executed by *QUEUE_DISPATCHER* thread with the specified 'partitionId'
    StorageUtil::shutdown(partitionId,
                          latch,
                          &d_fileStores,
                          d_clusterData_p->identity().description(),
                          d_clusterConfig);
}

void StorageManager::queueCreationCb(int                     partitionId,
                                     const bmqt::Uri&        uri,
                                     const mqbu::StorageKey& queueKey,
                                     const AppInfos&         appIdKeyPairs,
                                     bool                    isNewQueue)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    // This routine is executed at replica nodes when they received a queue
    // creation record from the primary in the partition stream.

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    if (isNewQueue) {
        mqbc::StorageUtil::createQueueStorageAsReplica(
            &d_storages[partitionId],
            d_storageLockVec[partitionId].get(),
            fs,
            d_domainFactory_p,
            uri,
            queueKey,
            appIdKeyPairs,
            0);
    }
    else {
        mqbc::StorageUtil::updateQueueStorageDispatched(
            &d_storages[partitionId],
            d_storageLockVec[partitionId].get(),
            d_domainFactory_p,
            fs->description(),
            uri,
            queueKey,
            appIdKeyPairs,
            0);
        // Ignore the return code of addVirtualStoragesInternal which can only
        // indicate if the VirtualStorage is already created.
    }
}

void StorageManager::queueDeletionCb(int                     partitionId,
                                     const bmqt::Uri&        uri,
                                     const mqbu::StorageKey& queueKey,
                                     const mqbu::StorageKey& appKey)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    // This routine is executed at replica nodes when they received a queue
    // deletion record from the primary in the partition stream.

    mqbc::StorageUtil::removeQueueStorageDispatched(
        &d_storages[partitionId],
        d_storageLockVec[partitionId].get(),
        d_fileStores[partitionId].get(),
        uri,
        queueKey,
        appKey);
}

void StorageManager::recoveredQueuesCb(int                    partitionId,
                                       const QueueKeyInfoMap* queueKeyInfoMap)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    const int numPartitions = static_cast<int>(d_fileStores.size());
    BSLS_ASSERT_SAFE(0 <= partitionId && partitionId < numPartitions);
    BSLS_ASSERT_SAFE(d_numPartitionsRecoveredQueues < numPartitions);

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping partition recovery.";
        return;  // RETURN
    }

    // Main logic
    StorageUtil::recoveredQueuesCb(&d_storages[partitionId],
                                   d_storageLockVec[partitionId].get(),
                                   d_fileStores[partitionId].get(),
                                   d_domainFactory_p,
                                   &d_unrecognizedDomainsLock,
                                   &d_unrecognizedDomains[partitionId],
                                   d_clusterState_p,
                                   d_clusterData_p->identity().description(),
                                   partitionId,
                                   queueKeyInfoMap,
                                   d_allocator_p);

    if (++d_numPartitionsRecoveredQueues < numPartitions) {
        return;  // RETURN
    }

    StorageUtil::dumpUnknownRecoveredDomains(
        d_clusterData_p->identity().description(),
        &d_unrecognizedDomainsLock,
        d_unrecognizedDomains);
}

void StorageManager::onWatchdog(int partitionId, int generation)
{
    // executed by the *SCHEDULER* thread

    dispatcher()->execute(
        bdlf::BindUtil::bind(&StorageManager::onWatchdogDispatched,
                             this,
                             partitionId,
                             generation),
        d_cluster_p);
}

void StorageManager::onWatchdogDispatched(int partitionId, int generation)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(partitionId >= 0 &&
                     partitionId <
                         d_clusterConfig.partitionConfig().numPartitions());

    WatchdogContext& ctx = d_watchdogContexts[partitionId];

    // Check if this watchdog is stale
    if (generation != ctx.d_generation) {
        BSLS_ASSERT_SAFE(generation < ctx.d_generation);
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: Ignoring stale watchdog event with generation "
                      << generation << ", current generation is "
                      << ctx.d_generation;
        return;  // RETURN
    }

    // Decrement retry counter
    const int retriesRemaining = ctx.d_retriesRemaining--;

    // Mark that watchdog has fired so that `do_startWatchdog` will schedule
    // a fresh timer on the next invocation.
    ctx.d_active = false;

    BMQTSK_ALARMLOG_ALARM("RECOVERY")
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: "
        << "Watchdog triggered because partition startup healing "
        << "sequence was not completed in the configured time of "
        << d_watchdogTimeoutInterval.totalSeconds() << " seconds. "
        << "Retries remaining: " << retriesRemaining << " of "
        << d_watchdogNumRetries << BMQTSK_ALARMLOG_END;

    if (retriesRemaining > 0) {
        PartitionFSMEventData eventData(
            d_clusterData_p->membership().selfNode(),
            -1,  // placeholder requestId
            partitionId,
            1);
        eventData.setWatchdogGeneration(generation);

        enqueuePartitionFSMEvent(PartitionFSM::Event::e_WATCHDOG, eventData);
    }
    else {
        // Retries exhausted, terminate the broker
        BMQTSK_ALARMLOG_ALARM("RECOVERY")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Watchdog retries exhausted after " << d_watchdogNumRetries
            << " attempts. Terminating broker." << BMQTSK_ALARMLOG_END;

        mqbu::ExitUtil::shutdown(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }
}

void StorageManager::onPartitionRecovery(int partitionId)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    bmqu::MemOutStream out;
    mqbs::StoragePrintUtil::printRecoveredStorages(
        out,
        d_storageLockVec[partitionId].get(),
        d_storages[partitionId],
        partitionId,
        d_clusterData_p->identity().description(),
        d_recoveryStartTimes[partitionId]);
    BALL_LOG_INFO << out.str();

    const int numRecovered = ++d_numPartitionsRecoveredFully;
    if (numRecovered != static_cast<int>(d_fileStores.size())) {
        BSLS_ASSERT_SAFE(numRecovered < static_cast<int>(d_fileStores.size()));
        return;  // RETURN
    }

    BSLMT_ONCE_DO
    {
        // First time healing logic

        out.reset();
        const bool success =
            mqbs::StoragePrintUtil::printStorageRecoveryCompletion(
                out,
                d_fileStores,
                d_clusterData_p->identity().description());
        BALL_LOG_INFO << out.str();

        if (success) {
            // Even though Cluster FSM and all Partition FSMs are now
            // healed, we must check that all partitions have an active
            // primary before transitioning ourself to E_AVAILABLE.
            if (allPartitionsAvailable()) {
                d_recoveryStatusCb(0);
            }
        }
        else {
            d_recoveryStatusCb(-1);
        }
    }
}

void StorageManager::enqueuePartitionFSMEvent(
    PartitionFSM::Event::Enum    event,
    const PartitionFSMEventData& eventData)
{
    // executed by the cluster *DISPATCHER* or *QUEUE_DISPATCHER* thread

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: Cluster is stopping; skip dispatching Event '"
                      << event << "' to Partition FSM.";
        return;  // RETURN
    }

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    if (fs->inDispatcherThread()) {
        enqueuePartitionFSMEventDispatched(event, eventData);
    }
    else {
        fs->execute(bdlf::BindUtil::bind(
            &StorageManager::enqueuePartitionFSMEventDispatched,
            this,
            event,
            eventData));
    }
}

void StorageManager::enqueuePartitionFSMEventDispatched(
    PartitionFSM::Event::Enum    event,
    const PartitionFSMEventData& eventData)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    const int partitionId = eventData.partitionId();

    // For WATCHDOG events, check generation count to ignore stale events
    if (event == PartitionFSM::Event::e_WATCHDOG) {
        const bsl::optional<int> generation = eventData.watchdogGeneration();
        if (generation.has_value() &&
            generation.value() !=
                d_watchdogContexts[partitionId].d_generation) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: Ignoring stale WATCHDOG event with "
                          << "generation " << generation.value()
                          << ", current generation is "
                          << d_watchdogContexts[partitionId].d_generation;
            return;  // RETURN
        }
    }

    // Do not perform extra checks if primaryLeaseId is unspecified.
    if (PartitionFSMEventData::k_INVALID_LEASE_ID !=
        eventData.primaryLeaseId()) {
        const PartitionInfo& pinfo = d_partitionInfoVec[partitionId];

        const bool isLeaseIdOutdated = eventData.primaryLeaseId() <
                                       pinfo.primaryLeaseId();
        const bool isPrimaryMismatch = eventData.primaryLeaseId() ==
                                           pinfo.primaryLeaseId() &&
                                       eventData.primary() &&
                                       pinfo.primary() &&
                                       eventData.primary()->nodeId() !=
                                           pinfo.primary()->nodeId();

        if (isLeaseIdOutdated || isPrimaryMismatch) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: dropping stale " << event << " event: source "
                          << eventData.source()->nodeDescription()
                          << ", event primaryLeaseId ["
                          << eventData.primaryLeaseId()
                          << "], current primaryLeaseId ["
                          << pinfo.primaryLeaseId() << "], event primary: "
                          << (eventData.primary()
                                  ? eventData.primary()->nodeDescription()
                                  : "** NULL **")
                          << ", current primary: "
                          << (pinfo.primary()
                                  ? pinfo.primary()->nodeDescription()
                                  : "** NULL **")
                          << ".";

            if (0 <= eventData.requestId()) {
                bmqp_ctrlmsg::ControlMessage controlMsg;
                controlMsg.rId() = eventData.requestId();
                bmqp_ctrlmsg::Status& response =
                    controlMsg.choice().makeStatus();

                response.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
                response.code()     = mqbi::ClusterErrorCode::e_UNKNOWN;
                response.message()  = "Primary mismatch";

                d_clusterData_p->messageTransmitter().sendMessageSafe(
                    controlMsg,
                    eventData.source());
            }
            return;
        }

        // Drop redundant CSL-originated DETECT events where
        // primary + leaseId is identical to current state.  REAPPLY
        // events must not be dropped here -- they carry the same
        // primary + leaseId intentionally (retry after watchdog
        // timeout or error recovery).
        const bool isIdentical = eventData.primaryLeaseId() ==
                                     pinfo.primaryLeaseId() &&
                                 eventData.primary() && pinfo.primary() &&
                                 eventData.primary()->nodeId() ==
                                     pinfo.primary()->nodeId();
        const bool isDetectEvent =
            (event == PartitionFSM::Event::e_DETECT_SELF_PRIMARY ||
             event == PartitionFSM::Event::e_DETECT_SELF_REPLICA);

        if (isIdentical && isDetectEvent) {
            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId
                          << "]: dropping redundant " << event
                          << " event with identical primary: "
                          << eventData.primary()->nodeDescription()
                          << " and leaseId: " << eventData.primaryLeaseId()
                          << ".";
            return;
        }
    }

    d_partitionFSMVec[partitionId]->enqueueEvent(event, eventData);
}

void StorageManager::setPrimaryStatusForPartitionDispatched(
    int                                partitionId,
    bmqp_ctrlmsg::PrimaryStatus::Value value)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    PartitionInfo& pinfo = d_partitionInfoVec[partitionId];
    if (!pinfo.primary()) {
        if (!d_cluster_p->isStopping()) {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << " Partition [" << partitionId << "]: "
                           << "Failed to set primary status to " << value
                           << " because primary is perceived as ** NULL **";
        }

        return;  // RETURN
    }
    BSLS_ASSERT_SAFE(pinfo.primaryLeaseId() > 0);

    const bmqp_ctrlmsg::PrimaryStatus::Value oldValue = pinfo.primaryStatus();
    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Setting the status of primary: "
                  << pinfo.primary()->nodeDescription()
                  << ", primaryLeaseId: " << pinfo.primaryLeaseId()
                  << ", from " << oldValue << " to " << value << ".";

    pinfo.setPrimaryStatus(value);
    if (bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE == value) {
        // TODO: This should be part of FSM instead of checking the state.
        if (!d_partitionFSMVec[partitionId]->isSelfHealed()) {
            BALL_LOG_WARN
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId
                << "]: Partition FSM is not yet healed; deferring setting "
                   "active primary in FileStore until healing is complete.";

            // will call idempotent 'FileStore::setActivePrimary' in
            // 'do_processBufferedPrimaryStatusAdvisories' upon transition to
            // 'REPLICA_HEALED'.

            return;  // RETURN
        }

        d_fileStores[partitionId]->setActivePrimary(pinfo.primary(),
                                                    pinfo.primaryLeaseId());

        if (oldValue != bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE &&
            allPartitionsAvailable()) {
            d_recoveryStatusCb(0);
        }
    }
}

void StorageManager::clearPrimaryForPartitionDispatched(
    int                  partitionId,
    mqbnet::ClusterNode* primary)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    BSLS_ASSERT_SAFE(primary);

    PartitionInfo& pinfo = d_partitionInfoVec[partitionId];
    if (primary != pinfo.primary()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId
                      << "]: Failed to clear primary as specified primary: "
                      << primary->nodeDescription()
                      << " is different from current perceived primary: "
                      << (pinfo.primary() ? pinfo.primary()->nodeDescription()
                                          : "** null **");
        return;  // RETURN
    }

    StorageUtil::clearPrimaryForPartition(
        d_fileStores[partitionId].get(),
        &pinfo,
        d_clusterData_p->identity().description(),
        partitionId);
}

void StorageManager::determineDataDestinations(
    DataDestinations*              destinations,
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(destinations);

    const int partitionId = eventData.partitionId();

    bsl::vector<NodeToPSNCtxMapCIter>& dataPushDestinations =
        destinations->d_dataPushDestinations;
    bsl::vector<NodeToPSNCtxMapCIter>& dataDropDestinations =
        destinations->d_dataDropDestinations;
    dataPushDestinations.clear();
    dataDropDestinations.clear();

    const NodeToPSNCtxMap& nodeToPSNCtxMap = d_nodeToPSNCtxMapVec[partitionId];
    mqbnet::ClusterNode* const selfNode =
        d_clusterData_p->membership().selfNode();
    BSLS_ASSERT_SAFE(nodeToPSNCtxMap.find(selfNode) != nodeToPSNCtxMap.end());
    const bmqp_ctrlmsg::PartitionSequenceNumber& selfPSN =
        nodeToPSNCtxMap.at(selfNode).d_PSN;
    const bmqp_ctrlmsg::PartitionSequenceNumber&
        selfFirstSyncAfterRolloverPSN =
            nodeToPSNCtxMap.at(selfNode).d_firstSyncPointAfterRolloverPSN;

    // Collect which nodes to check as potential data push/drop destinations
    bsl::vector<NodeToPSNCtxMapCIter> nodesToCheck;
    if (eventType == PartitionFSM::Event::e_REPLICA_STATE_RSPN ||
        eventType == PartitionFSM::Event::e_PRIMARY_STATE_RQST) {
        // Only check the replica that sent us a ReplicaStateResponse or
        // PrimaryStateRequest.
        mqbnet::ClusterNode* const source = eventData.source();
        BSLS_ASSERT_SAFE(source);
        BSLS_ASSERT_SAFE(source->nodeId() != selfNode->nodeId());

        NodeToPSNCtxMapCIter cit = nodeToPSNCtxMap.find(source);
        if (cit != nodeToPSNCtxMap.end()) {
            nodesToCheck.push_back(cit);
        }
        else {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << " Partition [" << partitionId << "]: "
                           << "Replica " << source->nodeDescription()
                           << " not found in nodeToPSNCtxMap, skipping.";
        }
    }
    else {
        // Either self primary has certified itself as
        // highest-sequence-number node, or has received a
        // `ReplicaDataResponsePull` from the up-to-date replica.

        BSLS_ASSERT_SAFE(
            eventType == PartitionFSM::Event::e_SELF_HIGHEST_SEQ ||
            eventType == PartitionFSM::Event::e_REPLICA_DATA_RSPN_PULL);

        for (NodeToPSNCtxMapCIter cit = nodeToPSNCtxMap.cbegin();
             cit != nodeToPSNCtxMap.cend();
             cit++) {
            nodesToCheck.push_back(cit);
        }
    }

    // Determine data push/drop destinations
    typedef bsl::vector<NodeToPSNCtxMapCIter>::const_iterator
        NodesToCheckCIter;
    for (NodesToCheckCIter nit = nodesToCheck.cbegin();
         nit != nodesToCheck.cend();
         nit++) {
        NodeToPSNCtxMapCIter cit = *nit;
        if (cit->first->nodeId() == selfNode->nodeId()) {
            continue;  // CONTINUE
        }
        const bmqp_ctrlmsg::PartitionSequenceNumber& nodePSN =
            cit->second.d_PSN;

        if (nodePSN != bmqp_ctrlmsg::PartitionSequenceNumber() &&
            cit->second.d_firstSyncPointAfterRolloverPSN !=
                selfFirstSyncAfterRolloverPSN) {
            BALL_LOG_WARN
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Replica " << cit->first->nodeDescription()
                << " has non-empty storage with different first sync point, "
                << "implying that it has missed rollover.  We need to send "
                << "ReplicaDataRequestDrop to this replica.";

            dataDropDestinations.emplace_back(cit);
            continue;  // CONTINUE
        }

        const mqbs::FileStore::LeaseIdToSeqNumMap& highestPSNs =
            fileStore(partitionId).highestSeqNums();
        mqbs::FileStore::LeaseIdToSeqNumMapCIter PSNCit = highestPSNs.find(
            nodePSN.primaryLeaseId());
        if (PSNCit != highestPSNs.end() &&
            nodePSN.sequenceNumber() > PSNCit->second) {
            BALL_LOG_WARN
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Replica " << cit->first->nodeDescription() << " has PSN "
                << mqbs::printPSN(nodePSN)
                << ", while the highest PSN for the same lease ID is "
                << mqbs::printPSN(PSNCit->first, PSNCit->second)
                << ", implying that it has extra irreconcilable records.  We "
                << "need to send ReplicaDataRequestDrop to this replica.";

            dataDropDestinations.emplace_back(cit);
            continue;  // CONTINUE
        }
        if (PSNCit == highestPSNs.end() && nodePSN.primaryLeaseId() > 0 &&
            nodePSN.primaryLeaseId() < selfPSN.primaryLeaseId()) {
            BALL_LOG_WARN
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Replica " << cit->first->nodeDescription() << " has PSN "
                << mqbs::printPSN(nodePSN)
                << ", whose lease id is lower than self's PSN "
                << mqbs::printPSN(selfPSN)
                << ", and there is no known highest PSN for the "
                << "same lease id.  This implies that this replica has "
                << "extra irreconcilable records, and we need to send "
                << "ReplicaDataRequestDrop to this replica.";

            dataDropDestinations.emplace_back(cit);
            continue;  // CONTINUE
        }

        if (nodePSN <= selfPSN) {
            // We need to send `ReplicaDataRequestPush` to all outdated and
            // up-to-date replicas.  It is important to inform up-to-date
            // replicas such that they know they can transition to healed
            // replica.
            BALL_LOG_INFO
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Replica " << cit->first->nodeDescription() << " has PSN "
                << mqbs::printPSN(nodePSN)
                << ", which is lower than or equal to self's PSN "
                << mqbs::printPSN(selfPSN)
                << ".  We need to send ReplicaDataRequestPush to this "
                << "replica.";

            dataPushDestinations.emplace_back(cit);
        }
        else {
            BALL_LOG_WARN
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Replica " << cit->first->nodeDescription() << " has PSN "
                << mqbs::printPSN(nodePSN)
                << ", which is higher than self's PSN "
                << mqbs::printPSN(selfPSN)
                << ".  We need to send ReplicaDataRequestDrop to this "
                << "replica.";

            dataDropDestinations.emplace_back(cit);
        }
    }
}

void StorageManager::sendReplicaDataRequestPush(
    const DataDestinations& destinations,
    int                     partitionId)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const NodeToPSNCtxMap& nodeToPSNCtxMap = d_nodeToPSNCtxMapVec.at(
        partitionId);
    mqbnet::ClusterNode* const selfNode =
        d_clusterData_p->membership().selfNode();
    BSLS_ASSERT_SAFE(nodeToPSNCtxMap.find(selfNode) != nodeToPSNCtxMap.end());

    // Send ReplicaDataRequestPush to destination replicas
    const bsl::vector<NodeToPSNCtxMapCIter>& destinationReplicas =
        destinations.d_dataPushDestinations;
    for (bsl::vector<NodeToPSNCtxMapCIter>::const_iterator cit =
             destinationReplicas.cbegin();
         cit != destinationReplicas.cend();
         ++cit) {
        mqbnet::ClusterNode* destNode = (*cit)->first;
        BSLS_ASSERT_SAFE(destNode->nodeId() != selfNode->nodeId());

        RequestSp request = d_clusterData_p->requestManager().createRequest();
        request->setComponentId(
            bmqp::RequestManagerComponentId::partitionFSM(partitionId));
        bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRqst =
            request->request()
                .choice()
                .makeClusterMessage()
                .choice()
                .makePartitionMessage()
                .choice()
                .makeReplicaDataRequest();

        replicaDataRqst.partitionId() = partitionId;
        replicaDataRqst.primaryLeaseId() =
            d_partitionInfoVec.at(partitionId).primaryLeaseId();
        replicaDataRqst.replicaDataType() =
            bmqp_ctrlmsg::ReplicaDataType::E_PUSH;
        replicaDataRqst.beginSequenceNumber() = (*cit)->second.d_PSN;
        replicaDataRqst.endSequenceNumber() =
            nodeToPSNCtxMap.at(selfNode).d_PSN;

        request->setResponseCb(
            bdlf::BindUtil::bind(&StorageManager::processReplicaDataResponse,
                                 this,
                                 bdlf::PlaceHolders::_1,
                                 destNode));

        const bmqt::GenericResult::Enum status =
            d_clusterData_p->cluster().sendRequest(request,
                                                   destNode,
                                                   bsls::TimeInterval(10));

        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Sent ReplicaDataRequestPush: " << replicaDataRqst
                      << " to " << destNode->nodeDescription() << ".";

        if (bmqt::GenericResult::e_SUCCESS != status) {
            PartitionFSMEventData failedPartitionFSMEventData(
                destNode,
                -1,  // placeholder responseId
                partitionId,
                1);

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_PUSH,
                failedPartitionFSMEventData);
        }
    }
}

void StorageManager::sendReplicaDataRequestDrop(
    const DataDestinations& destinations,
    int                     partitionId)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    mqbnet::ClusterNode* const selfNode =
        d_clusterData_p->membership().selfNode();
    BSLS_ASSERT_SAFE(d_nodeToPSNCtxMapVec.at(partitionId).find(selfNode) !=
                     d_nodeToPSNCtxMapVec.at(partitionId).end());

    // Send ReplicaDataRequestDrop to replicas with obsolete data
    const bsl::vector<NodeToPSNCtxMapCIter>& destinationReplicas =
        destinations.d_dataDropDestinations;
    for (bsl::vector<NodeToPSNCtxMapCIter>::const_iterator cit =
             destinationReplicas.cbegin();
         cit != destinationReplicas.cend();
         ++cit) {
        mqbnet::ClusterNode* destNode = (*cit)->first;
        BSLS_ASSERT_SAFE(destNode->nodeId() != selfNode->nodeId());

        RequestSp request = d_clusterData_p->requestManager().createRequest();
        request->setComponentId(
            bmqp::RequestManagerComponentId::partitionFSM(partitionId));
        bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRqst =
            request->request()
                .choice()
                .makeClusterMessage()
                .choice()
                .makePartitionMessage()
                .choice()
                .makeReplicaDataRequest();

        replicaDataRqst.partitionId() = partitionId;
        replicaDataRqst.primaryLeaseId() =
            d_partitionInfoVec.at(partitionId).primaryLeaseId();
        replicaDataRqst.replicaDataType() =
            bmqp_ctrlmsg::ReplicaDataType::E_DROP;

        request->setResponseCb(
            bdlf::BindUtil::bind(&StorageManager::processReplicaDataResponse,
                                 this,
                                 bdlf::PlaceHolders::_1,
                                 destNode));

        const bmqt::GenericResult::Enum status =
            d_clusterData_p->cluster().sendRequest(request,
                                                   destNode,
                                                   bsls::TimeInterval(10));

        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Sent ReplicaDataRequestDrop: " << replicaDataRqst
                      << " to " << destNode->nodeDescription() << ".";

        if (bmqt::GenericResult::e_SUCCESS != status) {
            PartitionFSMEventData failedPartitionFSMEventData(
                destNode,
                -1,  // placeholder responseId
                partitionId,
                1);

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_DROP,
                failedPartitionFSMEventData);
        }
    }
}

void StorageManager::primaryRemoveStorageImpl(int partitionId)
{
    // executed by the *QUEUE DISPATCHER* thread associated with 'partitionId'

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    BSLS_ASSERT_SAFE(!fs->isOpen());

    int rc = d_recoveryManager_mp->deprecateFileSet(partitionId);
    if (rc != 0) {
        BMQTSK_ALARMLOG_ALARM("FILE_IO")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Error while deprecating file set, rc: " << rc
            << BMQTSK_ALARMLOG_END;

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }

    bmqu::MemOutStream errorDesc;
    rc = d_recoveryManager_mp->createRecoveryFileSet(errorDesc,
                                                     fs,
                                                     partitionId);
    if (rc != 0) {
        BMQTSK_ALARMLOG_ALARM("FILE_IO")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Error while creating recovery file set, rc: " << rc
            << ", error: " << errorDesc.str() << BMQTSK_ALARMLOG_END;

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }

    NodePSNContext& selfNodeContext =
        d_nodeToPSNCtxMapVec.at(partitionId)
            .at(d_clusterData_p->membership().selfNode());
    selfNodeContext.d_PSN = bmqp_ctrlmsg::PartitionSequenceNumber();
}

void StorageManager::startSendDataChunksAsPrimary(
    const DataDestinations& destinations,
    int                     partitionId,
    int                     requestId)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    // End PSN is primary's latest PSN.
    const bmqp_ctrlmsg::PartitionSequenceNumber& endPSN =
        d_nodeToPSNCtxMapVec.at(partitionId)
            .at(d_clusterData_p->membership().selfNode())
            .d_PSN;

    // For each node, check if we need to send data chunks
    const bsl::vector<NodeToPSNCtxMapCIter>& destinationReplicas =
        destinations.d_dataPushDestinations;
    for (bsl::vector<NodeToPSNCtxMapCIter>::const_iterator cit =
             destinationReplicas.begin();
         cit != destinationReplicas.end();
         ++cit) {
        mqbnet::ClusterNode*                         destNode = (*cit)->first;
        const bmqp_ctrlmsg::PartitionSequenceNumber& beginPSN =
            (*cit)->second.d_PSN;
        if (beginPSN == endPSN) {
            // Replica in-sync with primary: no need to send data chunks
            continue;  // CONTINUE
        }
        BSLS_ASSERT_SAFE(beginPSN < endPSN);

        PartitionSeqNumDataRange dataRange(beginPSN, endPSN);
        int status = d_recoveryManager_mp->processSendDataChunks(
            partitionId,
            destNode,
            beginPSN,
            endPSN,
            fileStore(partitionId));

        PartitionFSMEventData sendPartitionFSMEventData(destNode,
                                                        requestId,
                                                        partitionId,
                                                        1,
                                                        dataRange);

        if (status != 0) {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << " Partition [" << partitionId << "]: "
                           << "Failure while sending data chunks "
                           << ", beginPSN = " << mqbs::printPSN(beginPSN)
                           << ", endPSN = " << mqbs::printPSN(endPSN)
                           << ", rc = " << status;

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_ERROR_SENDING_DATA_CHUNKS,
                sendPartitionFSMEventData);
        }
        else {
            BALL_LOG_INFO << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId << "]: "
                          << "Finished sending data chunks "
                          << ", beginPSN = " << mqbs::printPSN(beginPSN)
                          << ", endPSN = " << mqbs::printPSN(endPSN)
                          << ", rc = " << status;

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_DONE_SENDING_DATA_CHUNKS,
                sendPartitionFSMEventData);
        }
    }
}

void StorageManager::sendFailureResponse(
    int                                 requestId,
    mqbnet::ClusterNode*                destination,
    bmqp_ctrlmsg::StatusCategory::Value category,
    int                                 code,
    const bslstl::StringRef&            reason)
{
    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = requestId;

    bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
    status.category()            = category;
    status.code()                = code;
    status.message()             = reason;

    d_clusterData_p->messageTransmitter().sendMessageSafe(controlMsg,
                                                          destination);
}

bool StorageManager::validateReplicaDataRequest(
    int*                                    requestId,
    const bmqp_ctrlmsg::ReplicaDataRequest& request,
    const bdlb::NullableValue<int>&         rId,
    mqbnet::ClusterNode*                    source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(requestId);
    BSLS_ASSERT_SAFE(source);

    const char* const name = replicaDataRequestName(request.replicaDataType());

    if (rId.isNull()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Received ReplicaDataRequest" << name << ": "
                       << request << " from " << source->nodeDescription()
                       << " with no request id.  Dropping it.";

        return false;  // RETURN
    }

    const int id = rId.value();

    const int partitionId = request.partitionId();
    if (partitionId < 0 ||
        partitionId >= static_cast<int>(d_fileStores.size())) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Received ReplicaDataRequest" << name << ": "
                       << request << " from " << source->nodeDescription()
                       << " with invalid partitionId.  Sending failure "
                       << "response.";

        sendFailureResponse(id,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                            mqbi::ClusterErrorCode::e_NO_PARTITION,
                            "Invalid partitionId");
        return false;  // RETURN
    }
    if (source->nodeId() !=
        d_clusterState_p->partitionsInfo().at(partitionId).primaryNodeId()) {
        const mqbnet::ClusterNode* primaryNode =
            d_clusterState_p->partitionsInfo().at(partitionId).primaryNode();
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << " Received ReplicaDataRequest" << name << ": "
                       << request << " from " << source->nodeDescription()
                       << " but self's perceived primary is "
                       << (primaryNode ? primaryNode->nodeDescription()
                                       : " ** NULL **")
                       << ".  Sending failure response.";

        sendFailureResponse(id,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                            mqbi::ClusterErrorCode::e_SOURCE_NOT_PRIMARY,
                            "Source node is not recognized as the primary");
        return false;  // RETURN
    }

    *requestId = id;

    return true;
}

void StorageManager::processReplicaDataRequestPull(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(source);

    const bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataRequest();

    BSLS_ASSERT_SAFE(replicaDataRequest.replicaDataType() ==
                     bmqp_ctrlmsg::ReplicaDataType::E_PULL);

    int requestId = 0;
    if (!validateReplicaDataRequest(&requestId,
                                    replicaDataRequest,
                                    message.rId(),
                                    source)) {
        return;  // RETURN
    }

    const int partitionId = replicaDataRequest.partitionId();

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received ReplicaDataRequestPull: " << message << " from "
                  << source->nodeDescription() << ".";

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Self node is stopping; sending a failure response "
                      << "to ReplicaDataRequestPull.";

        sendFailureResponse(requestId,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                            mqbi::ClusterErrorCode::e_STOPPING,
                            "Self node is stopping");
        return;  // RETURN
    }

    if (replicaDataRequest.beginSequenceNumber() >=
        replicaDataRequest.endSequenceNumber()) {
        BALL_LOG_ERROR
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Received ReplicaDataRequestPull from "
            << source->nodeDescription() << " with begin PSN: "
            << mqbs::printPSN(replicaDataRequest.beginSequenceNumber())
            << " which is not below its end PSN: "
            << mqbs::printPSN(replicaDataRequest.endSequenceNumber())
            << ".  Sending failure response.";

        sendFailureResponse(requestId,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                            mqbi::ClusterErrorCode::e_STORAGE_FAILURE,
                            "Invalid sequence number range");
        return;  // RETURN
    }

    PartitionFSMEventData eventData(
        source,
        requestId,
        partitionId,
        1,
        source,
        replicaDataRequest.primaryLeaseId(),
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        0,
        PartitionSeqNumDataRange(replicaDataRequest.beginSequenceNumber(),
                                 replicaDataRequest.endSequenceNumber()));

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RQST_PULL,
                             eventData);
}

void StorageManager::processReplicaDataRequestPush(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataRequest();

    BSLS_ASSERT_SAFE(replicaDataRequest.replicaDataType() ==
                     bmqp_ctrlmsg::ReplicaDataType::E_PUSH);

    int requestId = 0;
    if (!validateReplicaDataRequest(&requestId,
                                    replicaDataRequest,
                                    message.rId(),
                                    source)) {
        return;  // RETURN
    }

    const int partitionId = replicaDataRequest.partitionId();

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received ReplicaDataRequestPush: " << message << " from "
                  << source->nodeDescription() << ".";

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Self node is stopping; sending a failure response "
                      << "to ReplicaDataRequestPush.";

        sendFailureResponse(requestId,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                            mqbi::ClusterErrorCode::e_STOPPING,
                            "Self node is stopping");
        return;  // RETURN
    }

    if (replicaDataRequest.beginSequenceNumber() >
        replicaDataRequest.endSequenceNumber()) {
        BALL_LOG_ERROR
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Received ReplicaDataRequestPush from "
            << source->nodeDescription() << " with begin PSN: "
            << mqbs::printPSN(replicaDataRequest.beginSequenceNumber())
            << " which is above its end PSN: "
            << mqbs::printPSN(replicaDataRequest.endSequenceNumber())
            << ".  Sending failure response.";

        sendFailureResponse(requestId,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_INVALID_ARGUMENT,
                            mqbi::ClusterErrorCode::e_STORAGE_FAILURE,
                            "Invalid sequence number range");
        return;  // RETURN
    }

    PartitionFSMEventData eventData(
        source,
        requestId,
        partitionId,
        1,
        source,
        replicaDataRequest.primaryLeaseId(),
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        source,
        PartitionSeqNumDataRange(replicaDataRequest.beginSequenceNumber(),
                                 replicaDataRequest.endSequenceNumber()));

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RQST_PUSH,
                             eventData);
}

void StorageManager::processReplicaDataRequestDrop(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataRequest();

    BSLS_ASSERT_SAFE(replicaDataRequest.replicaDataType() ==
                     bmqp_ctrlmsg::ReplicaDataType::E_DROP);

    int requestId = 0;
    if (!validateReplicaDataRequest(&requestId,
                                    replicaDataRequest,
                                    message.rId(),
                                    source)) {
        return;  // RETURN
    }

    const int partitionId = replicaDataRequest.partitionId();

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received ReplicaDataRequestDrop: " << message << " from "
                  << source->nodeDescription() << ".";

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Self node is stopping; sending a failure response "
                      << "to ReplicaDataRequestDrop.";

        sendFailureResponse(requestId,
                            source,
                            bmqp_ctrlmsg::StatusCategory::E_REFUSED,
                            mqbi::ClusterErrorCode::e_STOPPING,
                            "Self node is stopping");
        return;  // RETURN
    }

    PartitionFSMEventData eventData(source,
                                    requestId,
                                    partitionId,
                                    1,
                                    source,
                                    replicaDataRequest.primaryLeaseId());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RQST_DROP,
                             eventData);
}

void StorageManager::processPrimaryStateResponseDispatched(
    const RequestSp&     context,
    mqbnet::ClusterNode* responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_clusterData_p->cluster().isLocal());

    BSLS_ASSERT_SAFE(context->response().rId() != NULL);
    if (context->request().rId().isNull()) {
        BSLS_ASSERT_SAFE(context->response().rId().isNull());
    }
    else {
        BSLS_ASSERT_SAFE(context->request().rId().value() ==
                         context->response().rId().value());
    }

    const int responseId = context->response().rId().isNull()
                               ? -1
                               : context->response().rId().value();
    const bmqp_ctrlmsg::PrimaryStateRequest& request =
        context->request()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .primaryStateRequest();
    const int          partitionId    = request.partitionId();
    const unsigned int primaryLeaseId = request.primaryLeaseId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "PrimaryStateResponse.";
        return;  // RETURN
    }

    if (context->result() != bmqt::GenericResult::e_SUCCESS) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Received failure PrimaryStateResponse event "
                      << context->response() << " from primary "
                      << responder->nodeDescription();

        BSLS_ASSERT_SAFE(context->response().choice().isStatusValue());
        const bmqp_ctrlmsg::Status& status =
            context->response().choice().status();
        if (status.category() == bmqp_ctrlmsg::StatusCategory::E_CANCELED) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId << "]: "
                          << "Request was canceled, skip processing of "
                          << "PrimaryStateResponse.";
            return;  // RETURN
        }

        PartitionFSMEventData eventData(responder,
                                        responseId,
                                        partitionId,
                                        1,
                                        responder,
                                        primaryLeaseId);

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_FAIL_PRIMARY_STATE_RSPN,
            eventData);
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(context->response().choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(context->response()
                         .choice()
                         .clusterMessage()
                         .choice()
                         .isPartitionMessageValue());
    BSLS_ASSERT_SAFE(context->response()
                         .choice()
                         .clusterMessage()
                         .choice()
                         .partitionMessage()
                         .choice()
                         .isPrimaryStateResponseValue());

    const bmqp_ctrlmsg::PrimaryStateResponse& response =
        context->response()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .primaryStateResponse();
    BSLS_ASSERT_SAFE(response.partitionId() == partitionId);
    BSLS_ASSERT_SAFE(response.primaryLeaseId() == primaryLeaseId);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: Received PrimaryStateResponse " << context->response()
                  << " from " << responder->nodeDescription();

    PartitionFSMEventData eventData(
        responder,
        responseId,
        partitionId,
        1,
        responder,
        primaryLeaseId,
        response.latestSequenceNumber(),
        response.firstSyncPointAfterRolloverSequenceNumber());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_PRIMARY_STATE_RSPN,
                             eventData);
}

void StorageManager::processPrimaryStateResponse(
    const RequestSp&     context,
    mqbnet::ClusterNode* responder)
{
    // executed by *any* thread
    // dispatch to the CLUSTER DISPATCHER

    if (d_cluster_p->inDispatcherThread()) {
        processPrimaryStateResponseDispatched(context, responder);
    }
    else {
        d_dispatcher_p->execute(
            bdlf::BindUtil::bind(
                &StorageManager::processPrimaryStateResponseDispatched,
                this,
                context,
                responder),
            d_cluster_p);
    }
}

void StorageManager::processReplicaStateResponseDispatched(
    const RequestSp&     requestContext,
    mqbnet::ClusterNode* responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_clusterData_p->cluster().isLocal());

    const bmqp_ctrlmsg::ReplicaStateRequest& replicaStateRequest =
        requestContext->request()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaStateRequest();
    const int          requestPartitionId = replicaStateRequest.partitionId();
    const unsigned int primaryLeaseId = replicaStateRequest.primaryLeaseId();

    BSLS_ASSERT_SAFE(0 <= requestPartitionId &&
                     requestPartitionId <
                         static_cast<int>(d_fileStores.size()));

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << requestPartitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "ReplicaStateResponse.";
        return;  // RETURN
    }

    if (requestContext->result() != bmqt::GenericResult::e_SUCCESS) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << requestPartitionId << "]: "
                      << "Received failed ReplicaStateResponse "
                      << requestContext->response() << " from "
                      << responder->nodeDescription() << ".";

        const bmqp_ctrlmsg::Status& status =
            requestContext->response().choice().status();
        if (status.category() == bmqp_ctrlmsg::StatusCategory::E_CANCELED) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << requestPartitionId
                          << "]: Request was canceled, skip processing of "
                          << "ReplicaStateResponse.";
            return;  // RETURN
        }

        PartitionFSMEventData eventData(
            responder,
            -1,  // placeholder requestId
            requestPartitionId,
            1,
            d_clusterData_p->membership().selfNode(),
            primaryLeaseId);

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_FAIL_REPLICA_STATE_RSPN,
            eventData);
        return;  // RETURN
    }

    const int requestId = requestContext->response().rId().value();

    const bmqp_ctrlmsg::ReplicaStateResponse& response =
        requestContext->response()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaStateResponse();
    BSLS_ASSERT_SAFE(response.partitionId() == requestPartitionId);
    BSLS_ASSERT_SAFE(response.primaryLeaseId() == primaryLeaseId);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << requestPartitionId << "]: "
                  << "Received ReplicaStateResponse "
                  << requestContext->response() << " from "
                  << responder->nodeDescription();

    BSLS_ASSERT_SAFE(d_clusterState_p->partitionsInfo()
                         .at(response.partitionId())
                         .primaryNodeId() ==
                     d_clusterData_p->membership().selfNode()->nodeId());

    PartitionFSMEventData eventData(
        responder,
        requestId,
        response.partitionId(),
        1,
        d_clusterData_p->membership().selfNode(),
        primaryLeaseId,
        response.latestSequenceNumber(),
        response.firstSyncPointAfterRolloverSequenceNumber());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_STATE_RSPN,
                             eventData);
}

void StorageManager::processReplicaStateResponse(
    const RequestSp&     requestContext,
    mqbnet::ClusterNode* responder)
{
    // executed by *any* thread
    // dispatch to the CLUSTER DISPATCHER
    d_dispatcher_p->execute(
        bdlf::BindUtil::bind(
            &StorageManager::processReplicaStateResponseDispatched,
            this,
            requestContext,
            responder),
        d_cluster_p);
}

void StorageManager::processReplicaDataResponseDispatched(
    const RequestSp&     context,
    mqbnet::ClusterNode* responder)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_clusterData_p->cluster().isLocal());
    BSLS_ASSERT_SAFE(context->response().rId() != NULL);
    BSLS_ASSERT_SAFE(context->request().rId().value() ==
                     context->response().rId().value());

    const int responseId = context->response().rId().value();

    const bmqp_ctrlmsg::ReplicaDataRequest& request =
        context->request()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataRequest();
    const int          partitionId    = request.partitionId();
    const unsigned int primaryLeaseId = request.primaryLeaseId();
    const bmqp_ctrlmsg::ReplicaDataType::Value& dataType =
        request.replicaDataType();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "ReplicaDataResponse.";
        return;  // RETURN
    }

    if (context->result() != bmqt::GenericResult::e_SUCCESS) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << ": received FAIL_ReplicaDataResponse event "
                      << context->response() << " from replica "
                      << responder->nodeDescription();

        switch (dataType) {
        case bmqp_ctrlmsg::ReplicaDataType::E_PULL: {
            if (context->response().choice().isStatusValue() &&
                context->response().choice().status().code() ==
                    mqbi::ClusterErrorCode::e_IRRECONCILABLE_DATA) {
                PartitionFSMEventData eventData(
                    responder,
                    responseId,
                    partitionId,
                    1,
                    d_clusterData_p->membership().selfNode(),
                    primaryLeaseId,
                    request.endSequenceNumber(),
                    bmqp_ctrlmsg::PartitionSequenceNumber(),
                    responder);  // highestSeqNumNode
                enqueuePartitionFSMEvent(
                    PartitionFSM::Event::
                        e_IRRECONCILABLE_REPLICA_DATA_RSPN_PULL,
                    eventData);
            }
            else {
                PartitionFSMEventData eventData(
                    responder,
                    responseId,
                    partitionId,
                    1,
                    d_clusterData_p->membership().selfNode(),
                    primaryLeaseId);
                enqueuePartitionFSMEvent(
                    PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_PULL,
                    eventData);
            }
        } break;
        case bmqp_ctrlmsg::ReplicaDataType::E_PUSH: {
            PartitionFSMEventData eventData(
                responder,
                responseId,
                partitionId,
                1,
                d_clusterData_p->membership().selfNode(),
                primaryLeaseId);
            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_PUSH,
                eventData);
        } break;
        case bmqp_ctrlmsg::ReplicaDataType::E_DROP: {
            PartitionFSMEventData eventData(
                responder,
                responseId,
                partitionId,
                1,
                d_clusterData_p->membership().selfNode(),
                primaryLeaseId);
            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_DROP,
                eventData);
        } break;
        case bmqp_ctrlmsg::ReplicaDataType::E_UNKNOWN:
        default: {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << ": FAIL_ReplicaDataResponse has an unknown data "
                           << "type, ignoring.";
        } break;
        }
        return;  // RETURN
    }

    const bmqp_ctrlmsg::ReplicaDataResponse& response =
        context->response()
            .choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataResponse();
    BSLS_ASSERT_SAFE(response.partitionId() == partitionId);
    BSLS_ASSERT_SAFE(response.primaryLeaseId() == primaryLeaseId);
    BSLS_ASSERT_SAFE(response.beginSequenceNumber() ==
                     request.beginSequenceNumber());
    BSLS_ASSERT_SAFE(response.endSequenceNumber() ==
                     request.endSequenceNumber());

    int incrementCount = 0;
    if (dataType == bmqp_ctrlmsg::ReplicaDataType::E_PULL) {
        // Increment for both self and the replica node who healed self.
        incrementCount = 2;
    }
    else if (dataType == bmqp_ctrlmsg::ReplicaDataType::E_PUSH) {
        incrementCount = 1;
    }

    PartitionFSMEventData eventData(
        responder,
        responseId,
        partitionId,
        incrementCount,
        d_clusterData_p->membership().selfNode(),
        primaryLeaseId,
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        bmqp_ctrlmsg::PartitionSequenceNumber(),
        0,
        PartitionSeqNumDataRange(response.beginSequenceNumber(),
                                 response.endSequenceNumber()));

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: received ReplicaDataResponse " << context->response()
                  << " of type [" << dataType << "] from "
                  << responder->nodeDescription();

    switch (dataType) {
    case bmqp_ctrlmsg::ReplicaDataType::E_PULL: {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RSPN_PULL,
                                 eventData);
    } break;
    case bmqp_ctrlmsg::ReplicaDataType::E_PUSH: {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RSPN_PUSH,
                                 eventData);
    } break;
    case bmqp_ctrlmsg::ReplicaDataType::E_DROP: {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_DATA_RSPN_DROP,
                                 eventData);
    } break;
    case bmqp_ctrlmsg::ReplicaDataType::E_UNKNOWN:
    default: {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId
                       << "]: ReplicaDataResponse has an unknown data type, "
                       << "ignoring.";
    } break;
    }
}

void StorageManager::processReplicaDataResponse(const RequestSp&     context,
                                                mqbnet::ClusterNode* responder)
{
    // executed by *any* thread

    // dispatch to the CLUSTER DISPATCHER
    d_dispatcher_p->execute(
        bdlf::BindUtil::bind(
            &StorageManager::processReplicaDataResponseDispatched,
            this,
            context,
            responder),
        d_cluster_p);
}

void StorageManager::processShutdownEventDispatched(int partitionId)
{
    // executed by *QUEUE_DISPATCHER* thread with the specified 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: received shutdown event.";

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);

    StorageUtil::processShutdownEventDispatched(
        d_clusterData_p,
        &d_partitionInfoVec[partitionId],
        fs,
        partitionId);
}

void StorageManager::forceFlushFileStores()
{
    // executed by event scheduler's dispatcher thread

    StorageUtil::forceFlushFileStores(&d_fileStores);
}

void StorageManager::do_startWatchdog(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    WatchdogContext& ctx = d_watchdogContexts[partitionId];

    // Only start a new timer if no timer is currently active.  This
    // prevents resetting the timer during error retries (e.g.,
    // ERROR_RECEIVING_DATA_CHUNKS transitions that enqueue
    // REAPPLY_SELF_PRIMARY without stopping the watchdog).  After a
    // watchdog fires, `onWatchdogDispatched` sets `d_active` to false,
    // so a subsequent call here will start a fresh timer for the retry.
    if (!ctx.d_active) {
        ctx.d_eventHandle.release();

        const int generation = ctx.d_generation;
        d_clusterData_p->scheduler().scheduleEvent(
            &ctx.d_eventHandle,
            d_clusterData_p->scheduler().now() + d_watchdogTimeoutInterval,
            bdlf::BindUtil::bind(&StorageManager::onWatchdog,
                                 this,
                                 partitionId,
                                 generation));

        ctx.d_active = true;
    }
}

void StorageManager::do_stopWatchdog(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    WatchdogContext& ctx = d_watchdogContexts[partitionId];

    // Increment generation to invalidate any in-flight stale watchdog
    // triggers from the previous healing session and reset the retry counter
    // for the next healing session.
    ++ctx.d_generation;
    ctx.d_retriesRemaining = d_watchdogNumRetries;
    ctx.d_active           = false;

    const int rc = d_clusterData_p->scheduler().cancelEvent(ctx.d_eventHandle);
    if (rc != 0) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Failed to cancel Watchdog, rc: " << rc;
    }
}

void StorageManager::do_openRecoveryFileSet(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    BSLS_ASSERT_SAFE(fs->config().partitionId() == partitionId);
    if (fs->isOpen()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Not opening recovery file set because file store is "
                      << "already open";

        return;  // RETURN
    }

    bmqu::MemOutStream errorDesc;
    int rc = d_recoveryManager_mp->openRecoveryFileSet(errorDesc, partitionId);
    if (rc == 1) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "No recovery file set is found.  Create new set.";

        // Creating file set will populate the file headers.  We need to do
        // this before receiving data chunks from the recovery peer.
        rc = d_recoveryManager_mp->createRecoveryFileSet(errorDesc,
                                                         fs,
                                                         partitionId);
        if (rc != 0) {
            BMQTSK_ALARMLOG_ALARM("FILE_IO")
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Error while creating recovery file set, rc: " << rc
                << ", error: " << errorDesc.str() << BMQTSK_ALARMLOG_END;

            mqbu::ExitUtil::terminate(
                mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
        }
    }

    if (rc != 0) {
        BMQTSK_ALARMLOG_ALARM("FILE_IO")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Error while recovering file set from storage, rc: " << rc
            << ", error: " << errorDesc.str() << BMQTSK_ALARMLOG_END;
        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }
}

void StorageManager::do_closeRecoveryFileSet(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    BSLS_ASSERT_SAFE(fs->config().partitionId() == partitionId);
    if (fs->isOpen()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Since FileStore is already open, we can deduce that "
                      << "we didn't need to open recovery file set earlier, "
                      << "so there is no need to close now.";

        return;  // RETURN
    }

    const int rc = d_recoveryManager_mp->closeRecoveryFileSet(partitionId);
    if (rc != 0) {
        BMQTSK_ALARMLOG_ALARM("FILE_IO")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Failure while closing recovery file set, rc: " << rc
            << BMQTSK_ALARMLOG_END;

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }
}

void StorageManager::do_storeSelfSeq(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbnet::ClusterNode* selfNode   = d_clusterData_p->membership().selfNode();
    NodePSNContext&      nodePSNCtx = d_nodeToPSNCtxMapVec.at(
        partitionId)[selfNode];

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    if (fs->isOpen()) {
        nodePSNCtx.d_PSN.primaryLeaseId() = fs->writeHeadLeaseId();
        nodePSNCtx.d_PSN.sequenceNumber() = fs->writeHeadSeqNum();
    }
    else {
        const int rc = d_recoveryManager_mp->recoverPSN(&nodePSNCtx.d_PSN,
                                                        partitionId);
        if (rc != 0) {
            BMQTSK_ALARMLOG_ALARM("FILE_IO")
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Error while recovering PSN, rc: " << rc
                << BMQTSK_ALARMLOG_END;

            mqbu::ExitUtil::terminate(
                mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
        }
    }

    nodePSNCtx.d_firstSyncPointAfterRolloverPSN =
        getSelfFirstSyncPointAfterRolloverPSN(partitionId);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": In Partition [" << partitionId << "]'s FSM, "
                  << "storing self PSN as " << mqbs::printPSN(nodePSNCtx.d_PSN)
                  << ", first sync point after rollover as "
                  << mqbs::printPSN(
                         nodePSNCtx.d_firstSyncPointAfterRolloverPSN);
}

void StorageManager::do_storePrimarySeq(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    int partitionId = eventData.partitionId();
    const bmqp_ctrlmsg::PartitionSequenceNumber& PSN =
        eventData.partitionSequenceNumber();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BSLA_MAYBE_UNUSED const PartitionInfo& partitionInfo =
        d_partitionInfoVec[partitionId];
    BSLS_ASSERT_SAFE(partitionInfo.primary() == eventData.source());
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfReplica());

    // Information from 'ReplicaStateRequest' or 'PrimaryStateResponse' could
    // be stale; ignore if so.
    bool                hasNew = false;
    NodeToPSNCtxMapIter it     = d_nodeToPSNCtxMapVec[partitionId].find(
        eventData.source());
    if (it == d_nodeToPSNCtxMapVec[partitionId].end()) {
        NodePSNContext nodePSNContext(
            PSN,
            eventData.firstSyncPointAfterRolloverPSN());
        d_nodeToPSNCtxMapVec[partitionId].insert(
            bsl::make_pair(eventData.source(), nodePSNContext));
        hasNew = true;
    }
    else if (PSN > it->second.d_PSN) {
        it->second.d_PSN = PSN;
        it->second.d_firstSyncPointAfterRolloverPSN =
            eventData.firstSyncPointAfterRolloverPSN();
        hasNew = true;
    }

    if (hasNew) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": In Partition [" << partitionId << "]'s FSM, "
                      << "storing the PSN of "
                      << eventData.source()->nodeDescription() << " as "
                      << mqbs::printPSN(PSN)
                      << ", first sync point after rollover PSN: "
                      << mqbs::printPSN(
                             eventData.firstSyncPointAfterRolloverPSN());
    }
}

void StorageManager::do_storeReplicaSeq(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    const bmqp_ctrlmsg::PartitionSequenceNumber& PSN =
        eventData.partitionSequenceNumber();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary()->nodeId() ==
                     d_clusterData_p->membership().selfNode()->nodeId());

    // Information from 'PrimaryStateRequest' or 'ReplicaStateResponse'
    // could be stale; ignore if so.
    bool                hasNew = false;
    NodeToPSNCtxMapIter it     = d_nodeToPSNCtxMapVec[partitionId].find(
        eventData.source());
    if (it == d_nodeToPSNCtxMapVec[partitionId].end()) {
        NodePSNContext nodePSNContext(
            PSN,
            eventData.firstSyncPointAfterRolloverPSN());
        d_nodeToPSNCtxMapVec[partitionId].insert(
            bsl::make_pair(eventData.source(), nodePSNContext));
        hasNew = true;
    }
    else if (PSN > it->second.d_PSN ||
             eventType == PartitionFSM::Event::e_PRIMARY_STATE_RQST) {
        it->second.d_PSN = PSN;
        it->second.d_firstSyncPointAfterRolloverPSN =
            eventData.firstSyncPointAfterRolloverPSN();
        hasNew = true;
    }

    if (hasNew) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << ": In Partition [" << partitionId << "]'s FSM, "
                      << "storing the PSN of "
                      << eventData.source()->nodeDescription() << " as "
                      << mqbs::printPSN(PSN)
                      << ", first sync point after rollover PSN: "
                      << mqbs::printPSN(
                             eventData.firstSyncPointAfterRolloverPSN());
    }
}

void StorageManager::do_replicaStateRequest(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    bsl::vector<mqbnet::ClusterNode*> replicas;

    ClusterUtil::loadPeerNodes(&replicas, *d_clusterData_p);

    mqbnet::ClusterNode* selfNode = d_clusterData_p->membership().selfNode();
    BSLS_ASSERT_SAFE(d_nodeToPSNCtxMapVec[partitionId].find(selfNode) !=
                     d_nodeToPSNCtxMapVec[partitionId].end());

    const bmqp_ctrlmsg::PartitionSequenceNumber& selfPSN =
        d_nodeToPSNCtxMapVec[partitionId][selfNode].d_PSN;
    const bmqp_ctrlmsg::PartitionSequenceNumber selfFirstSyncAfterRolloverPSN =
        getSelfFirstSyncPointAfterRolloverPSN(partitionId);

    for (bsl::vector<mqbnet::ClusterNode*>::const_iterator it =
             replicas.cbegin();
         it != replicas.cend();
         ++it) {
        mqbnet::ClusterNode* replica = *it;

        RequestSp contextSp =
            d_clusterData_p->requestManager().createRequest();
        contextSp->setComponentId(
            bmqp::RequestManagerComponentId::partitionFSM(partitionId));

        bmqp_ctrlmsg::ReplicaStateRequest& replicaStateRequest =
            contextSp->request()
                .choice()
                .makeClusterMessage()
                .choice()
                .makePartitionMessage()
                .choice()
                .makeReplicaStateRequest();

        replicaStateRequest.partitionId()          = partitionId;
        replicaStateRequest.latestSequenceNumber() = selfPSN;
        replicaStateRequest.primaryLeaseId() =
            d_partitionInfoVec.at(partitionId).primaryLeaseId();

        // Get own first sync point after rollover PSN
        replicaStateRequest.firstSyncPointAfterRolloverSequenceNumber() =
            selfFirstSyncAfterRolloverPSN;

        contextSp->setResponseCb(
            bdlf::BindUtil::bind(&StorageManager::processReplicaStateResponse,
                                 this,
                                 bdlf::PlaceHolders::_1,
                                 replica));

        const bmqt::GenericResult::Enum status =
            d_clusterData_p->cluster().sendRequest(contextSp,
                                                   replica,
                                                   bsls::TimeInterval(10));

        if (bmqt::GenericResult::e_SUCCESS != status) {
            PartitionFSMEventData failedPartitionFSMEventData(
                replica,
                -1,  // placeholder responseId
                partitionId,
                1);

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_FAIL_REPLICA_STATE_RSPN,
                failedPartitionFSMEventData);
        }
    }
}

void StorageManager::do_replicaStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(eventData.source());
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(eventData.source()->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = eventData.requestId();

    bmqp_ctrlmsg::ClusterMessage& clusterMsg =
        controlMsg.choice().makeClusterMessage();
    bmqp_ctrlmsg::PartitionMessage& partitionMessage =
        clusterMsg.choice().makePartitionMessage();
    bmqp_ctrlmsg::ReplicaStateResponse& response =
        partitionMessage.choice().makeReplicaStateResponse();

    response.partitionId() = partitionId;
    response.primaryLeaseId() =
        d_partitionInfoVec.at(partitionId).primaryLeaseId();
    response.latestSequenceNumber() =
        d_nodeToPSNCtxMapVec[partitionId]
                            [d_clusterData_p->membership().selfNode()]
                                .d_PSN;

    // Get own first sync point after rollover PSN
    response.firstSyncPointAfterRolloverSequenceNumber() =
        getSelfFirstSyncPointAfterRolloverPSN(partitionId);

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": sent response " << controlMsg
                  << " to ReplicaStateRequest from primary node "
                  << eventData.source()->nodeDescription();
}

void StorageManager::do_failureReplicaStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(eventData.source());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId()               = eventData.requestId();
    bmqp_ctrlmsg::Status& response = controlMsg.choice().makeStatus();

    if (!d_partitionFSMVec[partitionId]->isSelfReplica()) {
        response.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        response.code()     = mqbi::ClusterErrorCode::e_NOT_REPLICA;
        response.message()  = "Not a replica";

        BALL_LOG_INFO
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Self not replica! Sent failure response " << controlMsg
            << " to ReplicaStateRequest from node claiming to be primary "
            << eventData.source()->nodeDescription() << ".";
    }
    else {
        BSLS_ASSERT_SAFE(partitionHealthState(partitionId) ==
                         PartitionFSM::State::e_REPLICA_WAITING);
        BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
        BSLS_ASSERT_SAFE(eventData.source()->nodeId() ==
                         d_partitionInfoVec[partitionId].primary()->nodeId());

        response.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        response.code()     = mqbi::ClusterErrorCode::e_REPLICA_WAITING;
        response.message()  = "Self replica waiting for PrimaryStateResponse";

        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Self is waiting for PrimaryStateResponse, and "
                      << "**must** reject the ReplicaStateRequest to prevent "
                      << "primary from healing us twice in a row, leading to "
                      << "duplicate work.  Sent failure response "
                      << controlMsg << " to ReplicaStateRequest from primary"
                      << eventData.source()->nodeDescription() << ".";
    }

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());
}

void StorageManager::do_logFailureReplicaStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    int                        partitionId = eventData.partitionId();
    const mqbnet::ClusterNode* sourceNode  = eventData.source();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BALL_LOG_WARN << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received failure ReplicaStateResponse from node "
                  << sourceNode->nodeDescription() << ".";
}

void StorageManager::do_logFailurePrimaryStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    int                        partitionId = eventData.partitionId();
    const mqbnet::ClusterNode* sourceNode  = eventData.source();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BALL_LOG_WARN << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received failure PrimaryStateResponse from node "
                  << (sourceNode ? sourceNode->nodeDescription()
                                 : "** NULL **")
                  << ".";
}

void StorageManager::do_logUnexpectedPrimaryStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    int                        partitionId = eventData.partitionId();
    const mqbnet::ClusterNode* source      = eventData.source();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(source);

    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->state() !=
                     PartitionFSM::State::e_REPLICA_WAITING);

    BALL_LOG_WARN << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received unexpected PrimaryStateResponse from node "
                  << source->nodeDescription() << ", while self is in "
                  << d_partitionFSMVec[partitionId]->state()
                  << " state.  Self should only receive PrimaryStateResponse "
                  << "when in REPLICA_WAITING state.";
}

void StorageManager::do_logUnexpectedFailurePrimaryStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    int                        partitionId = eventData.partitionId();
    const mqbnet::ClusterNode* source      = eventData.source();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(source);

    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->state() !=
                     PartitionFSM::State::e_REPLICA_WAITING);

    BALL_LOG_WARN
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: "
        << "Received unexpected failure PrimaryStateResponse from node "
        << source->nodeDescription() << ", while self is in "
        << d_partitionFSMVec[partitionId]->state()
        << " state.  Self should only receive failure PrimaryStateResponse "
        << "when in REPLICA_WAITING state.";
}

void StorageManager::do_primaryStateRequest(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* primary     = eventData.primary();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(primary->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfReplica());

    d_recoveryManager_mp->setLiveDataSource(primary, partitionId);

    RequestSp request = d_clusterData_p->requestManager().createRequest();
    request->setComponentId(
        bmqp::RequestManagerComponentId::partitionFSM(partitionId));

    bmqp_ctrlmsg::PrimaryStateRequest& primaryStateRequest =
        request->request()
            .choice()
            .makeClusterMessage()
            .choice()
            .makePartitionMessage()
            .choice()
            .makePrimaryStateRequest();

    primaryStateRequest.partitionId() = partitionId;
    primaryStateRequest.primaryLeaseId() =
        d_partitionInfoVec.at(partitionId).primaryLeaseId();
    primaryStateRequest.latestSequenceNumber() =
        d_nodeToPSNCtxMapVec[partitionId]
                            [d_clusterData_p->membership().selfNode()]
                                .d_PSN;

    // Get own first sync point after rollover PSN
    primaryStateRequest.firstSyncPointAfterRolloverSequenceNumber() =
        getSelfFirstSyncPointAfterRolloverPSN(partitionId);

    request->setResponseCb(
        bdlf::BindUtil::bind(&StorageManager::processPrimaryStateResponse,
                             this,
                             bdlf::PlaceHolders::_1,
                             primary));

    bmqt::GenericResult::Enum status = d_clusterData_p->cluster().sendRequest(
        request,
        primary,
        bsls::TimeInterval(10));

    if (bmqt::GenericResult::e_SUCCESS != status) {
        PartitionFSMEventData failedPartitionFSMEventData(
            primary,
            -1,  // placeholder responseId
            partitionId,
            1);

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_FAIL_PRIMARY_STATE_RSPN,
            failedPartitionFSMEventData);
    }
}

void StorageManager::do_primaryStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(eventData.source());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = eventData.requestId();

    bmqp_ctrlmsg::ClusterMessage& clusterMsg =
        controlMsg.choice().makeClusterMessage();
    bmqp_ctrlmsg::PartitionMessage& partitionMessage =
        clusterMsg.choice().makePartitionMessage();
    bmqp_ctrlmsg::PrimaryStateResponse& response =
        partitionMessage.choice().makePrimaryStateResponse();

    response.partitionId() = partitionId;
    response.primaryLeaseId() =
        d_partitionInfoVec.at(partitionId).primaryLeaseId();
    response.latestSequenceNumber() =
        d_nodeToPSNCtxMapVec[partitionId]
                            [d_clusterData_p->membership().selfNode()]
                                .d_PSN;

    // Get own first sync point after rollover PSN
    response.firstSyncPointAfterRolloverSequenceNumber() =
        getSelfFirstSyncPointAfterRolloverPSN(partitionId);

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": sent response " << controlMsg
                  << " to PrimaryStateRequest from replica node "
                  << eventData.source()->nodeDescription();
}

void StorageManager::do_failurePrimaryStateResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(eventData.source());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    // NOTE: Self could be the upcoming primary but Partition FSM hasn't been
    // notified yet.  It's okay because self will fail this request for now,
    // and follow up with a `ReplicaStateRequest` later.
    BSLS_ASSERT_SAFE(!d_partitionFSMVec[partitionId]->isSelfPrimary());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = eventData.requestId();

    bmqp_ctrlmsg::Status& response = controlMsg.choice().makeStatus();
    response.category()            = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
    response.code()                = mqbi::ClusterErrorCode::e_NOT_PRIMARY;
    response.message()             = "Not a primary";

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Self not primary! Sent failure response " << controlMsg
                  << " to PrimaryStateRequest from node who thinks otherwise "
                  << eventData.source()->nodeDescription() << ".";
}

void StorageManager::do_replicaDataResponsePush(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* destNode    = eventData.source();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfReplica());

    BSLS_ASSERT_SAFE(destNode);
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(destNode->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    if (eventData.requestId() >= 0) {
        // Responding immediately to a ReplicaDataRequestPush

        controlMsg.rId() = eventData.requestId();

        bmqp_ctrlmsg::ReplicaDataResponse& response =
            controlMsg.choice()
                .makeClusterMessage()
                .choice()
                .makePartitionMessage()
                .choice()
                .makeReplicaDataResponse();

        response.partitionId() = partitionId;
        response.primaryLeaseId() =
            d_partitionInfoVec[partitionId].primaryLeaseId();
        response.replicaDataType() = bmqp_ctrlmsg::ReplicaDataType::E_PUSH;
        response.beginSequenceNumber() =
            eventData.partitionSeqNumDataRange().first;
        response.endSequenceNumber() =
            eventData.partitionSeqNumDataRange().second;
    }
    else {
        // Responding after receiving all data chunks

        d_recoveryManager_mp->loadReplicaDataResponsePush(
            &controlMsg,
            partitionId,
            d_partitionInfoVec[partitionId].primaryLeaseId());
    }

    fileStore(partitionId).sendMessage(controlMsg, destNode);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Sent response " << controlMsg
                  << " to ReplicaDataRequestPush from primary node "
                  << destNode->nodeDescription() << ".";
}

void StorageManager::do_replicaDataRequestPull(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbnet::ClusterNode* destNode = eventData.highestSeqNumNode();
    BSLS_ASSERT_SAFE(destNode);
    BSLS_ASSERT_SAFE(destNode->nodeId() !=
                     d_clusterData_p->membership().selfNode()->nodeId());

    RequestSp request = d_clusterData_p->requestManager().createRequest();
    request->setComponentId(
        bmqp::RequestManagerComponentId::partitionFSM(partitionId));
    bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRequest =
        request->request()
            .choice()
            .makeClusterMessage()
            .choice()
            .makePartitionMessage()
            .choice()
            .makeReplicaDataRequest();

    replicaDataRequest.partitionId() = partitionId;
    replicaDataRequest.primaryLeaseId() =
        d_partitionInfoVec[partitionId].primaryLeaseId();
    replicaDataRequest.replicaDataType() =
        bmqp_ctrlmsg::ReplicaDataType::E_PULL;
    replicaDataRequest.beginSequenceNumber() =
        d_nodeToPSNCtxMapVec[partitionId]
                            [d_clusterData_p->membership().selfNode()]
                                .d_PSN;
    replicaDataRequest.endSequenceNumber() =
        d_nodeToPSNCtxMapVec[partitionId][destNode].d_PSN;

    request->setResponseCb(
        bdlf::BindUtil::bind(&StorageManager::processReplicaDataResponse,
                             this,
                             bdlf::PlaceHolders::_1,
                             destNode));

    const bmqt::GenericResult::Enum status =
        d_clusterData_p->cluster().sendRequest(request,
                                               destNode,
                                               bsls::TimeInterval(10));

    if (bmqt::GenericResult::e_SUCCESS != status) {
        PartitionFSMEventData failedPartitionFSMEventData(
            destNode,
            -1,  // placeholder responseId
            partitionId,
            1);

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_FAIL_REPLICA_DATA_RSPN_PULL,
            failedPartitionFSMEventData);
    }
}

void StorageManager::do_replicaDataResponsePull(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbnet::ClusterNode* destNode = eventData.source();
    BSLS_ASSERT_SAFE(destNode);
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(destNode->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = eventData.requestId();

    bmqp_ctrlmsg::ReplicaDataResponse& response =
        controlMsg.choice()
            .makeClusterMessage()
            .choice()
            .makePartitionMessage()
            .choice()
            .makeReplicaDataResponse();

    response.partitionId() = partitionId;
    response.primaryLeaseId() =
        d_partitionInfoVec[partitionId].primaryLeaseId();
    response.replicaDataType() = bmqp_ctrlmsg::ReplicaDataType::E_PULL;
    response.beginSequenceNumber() =
        eventData.partitionSeqNumDataRange().first;
    response.endSequenceNumber() = eventData.partitionSeqNumDataRange().second;

    fileStore(partitionId).sendMessage(controlMsg, destNode);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: Sent response "
                  << controlMsg
                  << " to ReplicaDataRequestPull from primary node "
                  << destNode->nodeDescription() << ".";
}

void StorageManager::do_failureReplicaDataResponsePull(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbnet::ClusterNode* destNode = eventData.source();
    BSLS_ASSERT_SAFE(destNode);
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(destNode->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    bmqp_ctrlmsg::ControlMessage controlMsg;
    controlMsg.rId() = eventData.requestId();

    bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
    status.category()            = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
    if (eventType == PartitionFSM::Event::e_IRRECONCILABLE_DATA) {
        status.code()    = mqbi::ClusterErrorCode::e_IRRECONCILABLE_DATA;
        status.message() = "Primary has irreconcilable data";
    }
    else if (eventType == PartitionFSM::Event::e_END_PSN_MISMATCH) {
        status.code()    = mqbi::ClusterErrorCode::e_END_PSN_MISMATCH;
        status.message() = "End PSN mismatch";
    }
    else {
        status.code()    = mqbi::ClusterErrorCode::e_STORAGE_FAILURE;
        status.message() = "Failed to send data chunks";
    }

    fileStore(partitionId).sendMessage(controlMsg, destNode);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Sent failure response " << controlMsg
                  << " to ReplicaDataRequestPull from primary node "
                  << destNode->nodeDescription() << ".";
}

void StorageManager::do_failureReplicaDataResponsePush(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    BSLA_MAYBE_UNUSED const PartitionFSMEventData&   eventData)
{
    // TODO: Complete Impl
}

void StorageManager::do_sendDataToReplicas(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec.at(partitionId)->isSelfPrimary());

    if (d_recoveryManager_mp->expectedDataChunks(partitionId)) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Not sending data chunks to replicas yet because "
                      << "self primary is still expecting recovery data "
                      << "chunks from the up-to-date replica.";

        return;  // RETURN
    }
    if (!fileStore(partitionId).isOpen()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Not sending data chunks to replicas yet because "
                      << "file store is not open.  When self is ready and "
                      << "opens the file store, it will trigger another "
                      << "attempt to send data chunks to replicas.";

        return;  // RETURN
    }

    DataDestinations destinations;
    determineDataDestinations(&destinations, eventType, eventData);
    sendReplicaDataRequestPush(destinations, partitionId);
    sendReplicaDataRequestDrop(destinations, partitionId);
    startSendDataChunksAsPrimary(destinations,
                                 partitionId,
                                 eventData.requestId());
}

void StorageManager::do_sendDataToPrimary(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(!d_recoveryManager_mp->expectedDataChunks(partitionId));

    // Self Replica is sending data to Destination Primary.
    BSLS_ASSERT_SAFE(eventType ==
                     PartitionFSM::Event::e_REPLICA_DATA_RQST_PULL);
    BSLS_ASSERT_SAFE(d_partitionFSMVec.at(partitionId)->isSelfReplica());

    mqbnet::ClusterNode* selfNode = d_clusterData_p->membership().selfNode();

    mqbnet::ClusterNode* const destNode = eventData.source();
    BSLS_ASSERT_SAFE(destNode->nodeId() != selfNode->nodeId());
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(destNode->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    const bmqp_ctrlmsg::PartitionSequenceNumber beginSeqNum =
        eventData.partitionSeqNumDataRange().first;
    const bmqp_ctrlmsg::PartitionSequenceNumber endSeqNum =
        eventData.partitionSeqNumDataRange().second;
    BSLS_ASSERT_SAFE(beginSeqNum < endSeqNum);

    PartitionFSMEventData sendPartitionFSMEventData(
        destNode,
        eventData.requestId(),
        partitionId,
        1,
        eventData.partitionSeqNumDataRange());

    const NodeToPSNCtxMap& nodeToPSNCtxMap = d_nodeToPSNCtxMapVec[partitionId];
    const NodeToPSNCtxMapCIter selfCit     = nodeToPSNCtxMap.find(selfNode);
    if (selfCit == nodeToPSNCtxMap.cend()) {
        BMQTSK_ALARMLOG_ALARM(PartitionFSM::k_PFSM_DEFECT_LOG_TAG)
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: " << "Self has no stored PSN while healing "
            << "as a replica.  Please review Partition FSM logic."
            << BMQTSK_ALARMLOG_END;

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_ERROR_SENDING_DATA_CHUNKS,
            sendPartitionFSMEventData);
        return;  // RETURN
    }

    if (endSeqNum != selfCit->second.d_PSN) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Primary " << destNode->nodeDescription()
                       << " requested data up to PSN "
                       << mqbs::printPSN(endSeqNum)
                       << ", which does not match self's current PSN "
                       << mqbs::printPSN(selfCit->second.d_PSN)
                       << ". Reply with a failure ReplicaDataResponsePull.";

        enqueuePartitionFSMEvent(PartitionFSM::Event::e_END_PSN_MISMATCH,
                                 sendPartitionFSMEventData);
        return;  // RETURN
    }

    // NOTE: In case the primary has missed rollover, it has already checked
    // during `do_primaryRemoveStorageIfNeeded` and has removed its own
    // storage, so we don't worry about that case.

    // Check if the primary's PSN (beginSeqNum) is irreconcilable with
    // replica's known highest PSNs.
    mqbs::FileStore::LeaseIdToSeqNumMap highestPSNs;
    const mqbs::FileStore&              fs = fileStore(partitionId);
    if (fs.isOpen()) {
        highestPSNs = fs.highestSeqNums();
    }
    else {
        const int rc = d_recoveryManager_mp->loadHighestSeqNums(&highestPSNs,
                                                                partitionId);
        if (rc != 0) {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << " Partition [" << partitionId << "]: "
                           << "Failed to load highest sequence numbers from "
                           << "recovery file set, rc = " << rc;

            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_ERROR_SENDING_DATA_CHUNKS,
                sendPartitionFSMEventData);
            return;  // RETURN
        }
    }
    mqbs::FileStore::LeaseIdToSeqNumMapCIter PSNCit = highestPSNs.find(
        beginSeqNum.primaryLeaseId());
    if (PSNCit != highestPSNs.end() &&
        beginSeqNum.sequenceNumber() > PSNCit->second) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Primary " << destNode->nodeDescription()
                      << " has PSN " << mqbs::printPSN(beginSeqNum)
                      << ", while the highest PSN for the same lease ID is "
                      << mqbs::printPSN(PSNCit->first, PSNCit->second)
                      << ", implying that primary has irreconcilable "
                      << "records.  We will reply with a failure "
                      << "ReplicaDataResponsePull.";

        enqueuePartitionFSMEvent(PartitionFSM::Event::e_IRRECONCILABLE_DATA,
                                 sendPartitionFSMEventData);
        return;  // RETURN
    }

    if (PSNCit == highestPSNs.end() && beginSeqNum.primaryLeaseId() > 0) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Primary " << destNode->nodeDescription()
                      << " has PSN " << mqbs::printPSN(beginSeqNum)
                      << ", whose lease id is lower than self's PSN "
                      << mqbs::printPSN(endSeqNum)
                      << ", and there is no known highest PSN for the "
                      << "same lease id.  This implies that this primary has "
                      << "extra irreconcilable records.  We will reply with a "
                      << "failure ReplicaDataResponsePull.";

        enqueuePartitionFSMEvent(PartitionFSM::Event::e_IRRECONCILABLE_DATA,
                                 sendPartitionFSMEventData);
        return;  // RETURN
    }

    const int status = d_recoveryManager_mp->processSendDataChunks(partitionId,
                                                                   destNode,
                                                                   beginSeqNum,
                                                                   endSeqNum,
                                                                   fs);

    if (status != 0) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Failure while sending data chunks "
                       << ", beginPSN = " << mqbs::printPSN(beginSeqNum)
                       << ", endPSN = " << mqbs::printPSN(endSeqNum)
                       << ", rc = " << status;

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_ERROR_SENDING_DATA_CHUNKS,
            sendPartitionFSMEventData);
    }
    else {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Finished sending data chunks "
                      << ", beginPSN = " << mqbs::printPSN(beginSeqNum)
                      << ", endPSN = " << mqbs::printPSN(endSeqNum)
                      << ", rc = " << status;

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_DONE_SENDING_DATA_CHUNKS,
            sendPartitionFSMEventData);
    }
}

void StorageManager::do_bufferLiveData(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* source      = eventData.source();

    bmqp::Event rawEvent(eventData.storageEvent(), d_allocator_p);
    BSLS_ASSERT_SAFE(rawEvent.isStorageEvent());

    const PartitionInfo& pinfo = d_partitionInfoVec[partitionId];

    bool skipAlarm = partitionHealthState(partitionId) ==
                     PartitionFSM::State::e_UNKNOWN;
    if (!StorageUtil::validateStorageEvent(
            rawEvent,
            partitionId,
            source,
            pinfo.primary(),
            pinfo.primaryStatus(),
            d_clusterData_p->identity().description(),
            skipAlarm,
            true)) {  // isFSMWorkflow
        return;       // RETURN
    }

    d_recoveryManager_mp->bufferStorageEvent(partitionId,
                                             eventData.storageEvent(),
                                             source);
}

void StorageManager::do_processBufferedLiveData(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* primary = d_partitionInfoVec[partitionId].primary();

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "buffered live data.";
        return;  // RETURN
    }

    mqbs::FileStore* fs = d_fileStores[static_cast<size_t>(partitionId)].get();
    BSLS_ASSERT_SAFE(fs);
    if (!fs->isOpen()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Cannot process buffered live data because "
                       << "file store is not opened.";

        return;  // RETURN
    }

    bsl::vector<bsl::shared_ptr<const bdlbb::Blob> > bufferedStorageEvents;
    int rc = d_recoveryManager_mp->loadBufferedStorageEvents(
        &bufferedStorageEvents,
        primary,
        partitionId);
    if (rc != 0) {
        return;  // RETURN
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Opened successfully, applying "
                  << bufferedStorageEvents.size()
                  << " buffered storage events to the partition.";

    for (bsl::vector<bsl::shared_ptr<const bdlbb::Blob> >::const_iterator cit =
             bufferedStorageEvents.cbegin();
         cit != bufferedStorageEvents.cend();
         ++cit) {
        rc = fs->processRecoveryEvent(*cit);
        if (rc != 0) {
            BMQTSK_ALARMLOG_ALARM("RECOVERY")
                << d_clusterData_p->identity().description() << " Partition ["
                << partitionId << "]: "
                << "Failed to apply buffered storage event, rc: " << rc
                << ". Closing the partition." << BMQTSK_ALARMLOG_END;
            fs->close(d_clusterConfig.partitionConfig().flushAtShutdown(),
                      false);

            PartitionFSMEventData eventDataLocal(primary,
                                                 -1,  // placeholder requestId
                                                 partitionId,
                                                 1);

            enqueuePartitionFSMEvent(PartitionFSM::Event::e_ISSUE_LIVESTREAM,
                                     eventDataLocal);
            break;  // BREAK
        }
    }
}

void StorageManager::do_clearBufferedLiveData(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    // NOTE: As a healing replica, upon e_REPLICA_DATA_RQST_PUSH FSM event, we
    // *must* clear buffered live data because it is possible that the buffered
    // data contains duplicate records as the recovery data primary is about to
    // send us.

    d_recoveryManager_mp->clearBufferedStorageEvent(partitionId);
}

void StorageManager::do_processBufferedPrimaryStatusAdvisories(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "primary status advisory.";
        return;  // RETURN
    }

    d_cluster_p->processBufferedPrimaryStatusAdvisories(partitionId);

    PartitionInfo& pinfo = d_partitionInfoVec[partitionId];

    // we check this either upon transition to HEALED (this action) or after
    // (in setPrimaryStatusForPartitionDispatched)

    // TODO: is it possible to have buffered advisories and E_ACTIVE status?
    if (pinfo.primaryStatus() == bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE) {
        d_fileStores[partitionId]->setActivePrimary(pinfo.primary(),
                                                    pinfo.primaryLeaseId());

        if (allPartitionsAvailable()) {
            d_recoveryStatusCb(0);
        }
    }
}

void StorageManager::do_processLiveData(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* source      = eventData.source();

    // Do process events while Stopping, otherwise can miss sync point.

    bmqp::Event rawEvent(eventData.storageEvent(), d_allocator_p);
    BSLS_ASSERT_SAFE(rawEvent.isStorageEvent());

    const PartitionInfo& pinfo = d_partitionInfoVec[partitionId];

    bool skipAlarm = partitionHealthState(partitionId) ==
                     PartitionFSM::State::e_UNKNOWN;
    if (!StorageUtil::validateStorageEvent(
            rawEvent,
            partitionId,
            source,
            pinfo.primary(),
            pinfo.primaryStatus(),
            d_clusterData_p->identity().description(),
            skipAlarm,
            true)) {  // isFSMWorkflow
        return;       // RETURN
    }

    mqbs::FileStore* fs = d_fileStores[static_cast<size_t>(partitionId)].get();
    BSLS_ASSERT_SAFE(fs && fs->isOpen());

    // The FileStore alarms on a dropped event, and this layer has no
    // recovery action to take, so the result is not consulted here.

    fs->processStorageEvent(eventData.storageEvent(),
                            false /* isPartitionSyncEvent */,
                            source);
}

void StorageManager::do_setPrimary(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* primary     = eventData.primary();
    const unsigned int   leaseId     = eventData.primaryLeaseId();

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    BSLS_ASSERT_SAFE(primary);

    PartitionInfo& pinfo = d_partitionInfoVec[partitionId];
    if (pinfo.primary() && (pinfo.primary()->nodeId() == primary->nodeId())) {
        pinfo.setPrimaryLeaseId(leaseId);
        return;  // RETURN
    }

    pinfo.setPrimary(primary);
    pinfo.setPrimaryLeaseId(leaseId);
    pinfo.setPrimaryStatus(bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE);
}

void StorageManager::do_cleanupMetadata(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->state() ==
                         PartitionFSM::State::e_UNKNOWN ||
                     d_partitionFSMVec[partitionId]->state() ==
                         PartitionFSM::State::e_STOPPED);

    d_nodeToPSNCtxMapVec[partitionId].clear();
    d_numReplicaDataResponsesReceivedVec[partitionId] = 0;
    d_recoveryManager_mp->resetReceiveDataCtx(partitionId);
}

void StorageManager::do_clearPrimary(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    StorageUtil::clearPrimaryForPartition(
        d_fileStores[partitionId].get(),
        &d_partitionInfoVec[partitionId],
        d_clusterData_p->identity().description(),
        partitionId);
}

void StorageManager::do_cancelRequests(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    bmqp_ctrlmsg::ControlMessage response;
    bmqp_ctrlmsg::Status&        failure = response.choice().makeStatus();
    failure.category() = bmqp_ctrlmsg::StatusCategory::E_CANCELED;
    failure.code()     = mqbi::ClusterErrorCode::e_UNKNOWN;
    failure.message()  = "Cancellation by Partition FSM";

    d_clusterData_p->requestManager().cancelComponentRequests(
        response,
        bmqp::RequestManagerComponentId::partitionFSM(partitionId));
}

void StorageManager::do_setExpectedDataChunkRange(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId       = eventData.partitionId();
    mqbnet::ClusterNode* highestSeqNumNode = eventData.highestSeqNumNode();

    const mqbs::FileStore& fs = fileStore(partitionId);

    if (eventType == PartitionFSM::Event::e_REPLICA_HIGHEST_SEQ ||
        eventType ==
            PartitionFSM::Event::e_IRRECONCILABLE_REPLICA_DATA_RSPN_PULL) {
        // Self Primary is expecting data from highest seq num replica.

        const bmqp_ctrlmsg::PartitionSequenceNumber selfSeqNum =
            d_nodeToPSNCtxMapVec.at(partitionId)
                .at(d_clusterData_p->membership().selfNode())
                .d_PSN;

        d_recoveryManager_mp->setExpectedDataChunkRange(
            partitionId,
            fs,
            highestSeqNumNode,
            selfSeqNum,
            eventData.partitionSequenceNumber());
    }
    else if (eventType == PartitionFSM::Event::e_REPLICA_DATA_RQST_PUSH) {
        // Self Replica is expecting data from the primary.

        if (eventData.partitionSeqNumDataRange().first ==
            eventData.partitionSeqNumDataRange().second) {
            // Self Replica is up-to-date with the primary, thus not expecting
            // data chunks.

            PartitionFSMEventData eventDataOut(
                highestSeqNumNode,
                eventData.requestId(),
                partitionId,
                1,  // incrementCount
                eventData.partitionSeqNumDataRange());
            enqueuePartitionFSMEvent(
                PartitionFSM::Event::e_DONE_RECEIVING_DATA_CHUNKS,
                eventDataOut);

            return;  // RETURN
        }

        d_recoveryManager_mp->setExpectedDataChunkRange(
            partitionId,
            fs,
            highestSeqNumNode,
            eventData.partitionSeqNumDataRange().first,
            eventData.partitionSeqNumDataRange().second,
            eventData.requestId());
    }
    else {
        bmqu::MemOutStream out;
        out << "Partition [" << partitionId << "]'s FSM "
            << "(state = '" << d_partitionFSMVec[partitionId]->state() << "')"
            << ": Unexpected event '" << eventType
            << "' caused action 'do_setExpectedDataChunkRange'.";
        BSLS_ASSERT_SAFE(false && out.str().data());
    }
}

void StorageManager::do_resetReceiveDataCtx(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    d_recoveryManager_mp->resetReceiveDataCtx(eventData.partitionId());
}

void StorageManager::do_attemptOpenStorage(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(!d_recoveryManager_mp->expectedDataChunks(partitionId));

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);
    BSLS_ASSERT_SAFE(fs->config().partitionId() == partitionId);

    if (fs->isOpen()) {
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Not opening FileStore because it's already opened.";
        return;  // RETURN
    }

    // Hand over the cluster state only when self is the primary.
    QueueKeyInfoMap* const queueKeyInfoMap =
        d_partitionFSMVec.at(partitionId)->isSelfPrimary()
            ? d_queueKeyInfoMapVec.at(partitionId).get()
            : 0;

    // Conform may append unreplicated corrective records; they reach replicas
    // only because storeSelfSeq and sendDataToReplicas run right after this
    // action in the primary transitions.  Keep that order.
    const int rc = fs->open(queueKeyInfoMap,
                            d_partitionInfoVec[partitionId].primaryLeaseId());
    if (0 != rc) {
        BMQTSK_ALARMLOG_ALARM("FILE_IO")
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Failed to open FileStore after recovery was finished, "
            << "rc: " << rc << BMQTSK_ALARMLOG_END;

        mqbu::ExitUtil::terminate(mqbu::ExitCode::e_RECOVERY_FAILURE);  // EXIT
    }
}

void StorageManager::do_updateStorage(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int            partitionId = eventData.partitionId();
    mqbnet::ClusterNode* source      = eventData.source();
    BSLS_ASSERT_SAFE(source);

    bmqp::Event rawEvent(eventData.storageEvent(), d_allocator_p);
    BSLS_ASSERT_SAFE(rawEvent.isPartitionSyncEvent());

    // A partition-sync event is received in one of the following
    // scenarios:
    // 1) The chosen syncing peer ('source') sends missing storage events to
    //    the newly chosen primary (self).
    // 2) A newly chosen primary ('source') sends missing storage events to
    //    replica (self).

    const PartitionInfo& pinfo = d_partitionInfoVec[partitionId];
    if (!StorageUtil::validatePartitionSyncEvent(rawEvent,
                                                 partitionId,
                                                 source,
                                                 pinfo,
                                                 *d_clusterData_p,
                                                 true)) {  // isFSMWorkflow
        return;                                            // RETURN
    }

    if (pinfo.primary()->nodeId() ==
        d_clusterData_p->membership().selfNode()->nodeId()) {
        // If self is primary for this partition, self must be passive.

        if (bmqp_ctrlmsg::PrimaryStatus::E_PASSIVE != pinfo.primaryStatus()) {
            BALL_LOG_ERROR << d_clusterData_p->identity().description()
                           << " Partition [" << partitionId << "]: "
                           << "Received a partition sync event from: "
                           << source->nodeDescription()
                           << ", while self is ACTIVE replica.";
            return;  // RETURN
        }
    }
    else if (pinfo.primary()->nodeId() != source->nodeId()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Received a partition sync event from: "
                       << source->nodeDescription()
                       << ", but neither self is primary nor the sender is "
                       << "perceived as the primary.";
        return;  // RETURN
    }

    BSLS_ASSERT_SAFE(d_fileStores.size() >
                     static_cast<unsigned int>(partitionId));

    // Get first sync point after rollover PSN from source node.
    NodeToPSNCtxMapIter it = d_nodeToPSNCtxMapVec[partitionId].find(source);
    BSLS_ASSERT_SAFE(it != d_nodeToPSNCtxMapVec[partitionId].end());
    bmqp_ctrlmsg::PartitionSequenceNumber firstSyncPointAfterRolloverSeqNum =
        it->second.d_firstSyncPointAfterRolloverPSN;

    mqbs::FileStore* fs =
        d_fileStores[static_cast<unsigned int>(partitionId)].get();
    BSLS_ASSERT_SAFE(fs);

    const int rc = d_recoveryManager_mp->processReceiveDataChunks(
        eventData.storageEvent(),
        source,
        fs,
        partitionId,
        firstSyncPointAfterRolloverSeqNum);

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received status " << rc
                  << " for receiving data chunks from Recovery Manager.";

    PartitionFSMEventData eventDataOut(source,
                                       -1,  // placeholder requestId
                                       partitionId,
                                       1);

    // As replica, we will send either success or failure
    // ReplicaDataResponsePush/Drop depending on 'rc'.
    if (rc == 1) {
        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_DONE_RECEIVING_DATA_CHUNKS,
            eventDataOut);
    }
    else if (rc != 0) {
        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_ERROR_RECEIVING_DATA_CHUNKS,
            eventDataOut);
    }
    // Note: 'rc == 0' means that we have received some data chunks, but
    // more is coming, and there is no need to trigger FSM event.
}

void StorageManager::do_primaryRemoveStorageIfNeeded(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    // Self Primary is expecting data from highest seq num replica.
    BSLS_ASSERT_SAFE(eventType == PartitionFSM::Event::e_REPLICA_HIGHEST_SEQ);

    const int            partitionId       = eventData.partitionId();
    mqbnet::ClusterNode* highestSeqNumNode = eventData.highestSeqNumNode();
    BSLS_ASSERT_SAFE(highestSeqNumNode);

    // Check if self primary missed rollover
    const bmqp_ctrlmsg::PartitionSequenceNumber&
        selfFirstSyncAfterRolloverPSN =
            d_nodeToPSNCtxMapVec.at(partitionId)
                .at(d_clusterData_p->membership().selfNode())
                .d_firstSyncPointAfterRolloverPSN;
    if (selfFirstSyncAfterRolloverPSN !=
        eventData.firstSyncPointAfterRolloverPSN()) {
        BALL_LOG_WARN
            << d_clusterData_p->identity().description() << " Partition ["
            << partitionId << "]: "
            << "Self's primary is out of sync with highest PSN replica"
            << highestSeqNumNode->nodeDescription() << " and cannot be "
            << "healed trivially. Removing entire storage and requesting it "
            << "from highest replica.";

        primaryRemoveStorageImpl(partitionId);
    }
}

void StorageManager::do_primaryRemoveStorage(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec.at(partitionId)->isSelfPrimary());

    mqbnet::ClusterNode* highestSeqNumNode = eventData.highestSeqNumNode();
    BSLS_ASSERT_SAFE(highestSeqNumNode);

    BALL_LOG_WARN << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Replica " << highestSeqNumNode->nodeDescription()
                  << " reported irreconcilable data on self primary. "
                  << "Removing entire storage and requesting it from replica.";

    primaryRemoveStorageImpl(partitionId);
}

void StorageManager::do_removeStorageAndSendReplicaDataDropResponse(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfReplica());
    mqbnet::ClusterNode* destNode = eventData.source();
    BSLS_ASSERT_SAFE(destNode);
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(destNode->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());

    BALL_LOG_WARN
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: "
        << "self's storage is out of sync with primary and cannot be "
        << "healed trivially. Removing entire storage and requesting it from "
        << "primary.";

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);

    bool deprecateSuccess = false;
    if (fs->isOpen()) {
        if (0 == fs->close(false, true)) {  // flush, archive
            deprecateSuccess = true;
        }
    }
    else {
        if (0 == d_recoveryManager_mp->deprecateFileSet(partitionId)) {
            deprecateSuccess = true;
        }
    }

    bmqp_ctrlmsg::ControlMessage controlMsg;
    BSLS_ASSERT_SAFE(eventData.requestId() >= 0);
    controlMsg.rId() = eventData.requestId();

    if (deprecateSuccess) {
        bmqp_ctrlmsg::ReplicaDataResponse& response =
            controlMsg.choice()
                .makeClusterMessage()
                .choice()
                .makePartitionMessage()
                .choice()
                .makeReplicaDataResponse();

        response.partitionId() = partitionId;
        response.primaryLeaseId() =
            d_partitionInfoVec[partitionId].primaryLeaseId();
        response.replicaDataType() = bmqp_ctrlmsg::ReplicaDataType::E_DROP;
        response.beginSequenceNumber() =
            eventData.partitionSeqNumDataRange().first;
        response.endSequenceNumber() =
            eventData.partitionSeqNumDataRange().second;
    }
    else {
        bmqp_ctrlmsg::Status& response = controlMsg.choice().makeStatus();
        response.category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        response.code()     = mqbi::ClusterErrorCode::e_STORAGE_FAILURE;
        response.message()  = "Failed to remove storage";
    }

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Sent response " << controlMsg
                  << " to ReplicaDataRequestDrop from primary node "
                  << destNode->nodeDescription() << ".";
}

void StorageManager::do_incrementNumRplcaDataRspn(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId    = eventData.partitionId();
    const int incrementCount = eventData.incrementCount();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());
    BSLS_ASSERT_SAFE(incrementCount >= 1);

    mqbs::FileStore* fs = d_fileStores[static_cast<size_t>(partitionId)].get();
    BSLS_ASSERT_SAFE(fs);
    if (!fs->isOpen()) {
        BALL_LOG_ERROR << d_clusterData_p->identity().description()
                       << " Partition [" << partitionId << "]: "
                       << "Not incrementing num ReplicaDataResponses because "
                       << "file store is not opened.";

        return;  // RETURN
    }

    d_numReplicaDataResponsesReceivedVec[partitionId] += incrementCount;
}

void StorageManager::do_checkQuorumRplcaDataRspn(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());

    if (d_numReplicaDataResponsesReceivedVec[partitionId] >=
        getSeqNumQuorum()) {
        // If we have a quorum of replica data responses (including self)
        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "A quorum ("
                      << d_numReplicaDataResponsesReceivedVec[partitionId]
                      << ") of cluster nodes now has healed partitions. "
                      << "Transitiong self to healed primary";

        enqueuePartitionFSMEvent(
            PartitionFSM::Event::e_QUORUM_REPLICA_DATA_RSPN,
            eventData);
    }
}

void StorageManager::do_reapplyEvent(PartitionStateTableEvent::Enum eventType,
                                     const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << " Re-apply event: " << eventType
                  << " in the Partition FSM.";

    enqueuePartitionFSMEvent(eventType, eventData);
}

void StorageManager::do_checkQuorumSeq(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());

    if (d_nodeToPSNCtxMapVec[partitionId].size() >= getSeqNumQuorum()) {
        // If we have a quorum of Replica PSNs (including self PSN)

        BALL_LOG_INFO << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Achieved a quorum of PSNs with a count of "
                      << d_nodeToPSNCtxMapVec[partitionId].size();

        enqueuePartitionFSMEvent(PartitionFSM::Event::e_QUORUM_REPLICA_SEQ,
                                 eventData);
    }
}

void StorageManager::do_findHighestSeq(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());
    BSLS_ASSERT_SAFE(d_nodeToPSNCtxMapVec[partitionId].size() >=
                     getSeqNumQuorum());

    const NodeToPSNCtxMap& nodeToPSNCtxMap = d_nodeToPSNCtxMapVec.at(
        partitionId);

    // Initialize highest PSN with self/primary PSN.
    mqbnet::ClusterNode* highestPSNNode =
        d_clusterData_p->membership().selfNode();
    bmqp_ctrlmsg::PartitionSequenceNumber highestPSN(
        nodeToPSNCtxMap.at(highestPSNNode).d_PSN);
    bmqp_ctrlmsg::PartitionSequenceNumber
        highestPartitionFirstSyncPointAfterRolloverPSN(
            nodeToPSNCtxMap.at(highestPSNNode)
                .d_firstSyncPointAfterRolloverPSN);

    // Find out highest PSN and number of up-to-date nodes.
    for (NodeToPSNCtxMapCIter cit = nodeToPSNCtxMap.cbegin();
         cit != nodeToPSNCtxMap.cend();
         cit++) {
        if (cit->second.d_PSN > highestPSN) {
            highestPSNNode = cit->first;
            highestPSN     = cit->second.d_PSN;
            highestPartitionFirstSyncPointAfterRolloverPSN =
                cit->second.d_firstSyncPointAfterRolloverPSN;
        }
    }

    const unsigned int primaryLeaseId =
        d_partitionInfoVec[partitionId].primaryLeaseId();
    const bool selfHighestPSN = highestPSNNode ==
                                d_clusterData_p->membership().selfNode();

    PartitionFSMEventData newPartitionFSMEventData(
        d_clusterData_p->membership().selfNode(),
        -1,  // placeholder requestId
        partitionId,
        1,  // incrementCount
        d_clusterData_p->membership().selfNode(),
        primaryLeaseId,
        highestPSN,
        highestPartitionFirstSyncPointAfterRolloverPSN,
        highestPSNNode);

    if (selfHighestPSN) {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_SELF_HIGHEST_SEQ,
                                 newPartitionFSMEventData);
    }
    else {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_HIGHEST_SEQ,
                                 newPartitionFSMEventData);
    }
}

void StorageManager::do_flagFailedReplicaSeq(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionInfoVec[partitionId].primary());
    BSLS_ASSERT_SAFE(d_clusterData_p->membership().selfNode()->nodeId() ==
                     d_partitionInfoVec[partitionId].primary()->nodeId());
    BSLS_ASSERT_SAFE(d_clusterData_p->membership().selfNode()->nodeId() !=
                     eventData.source()->nodeId());

    d_nodeToPSNCtxMapVec[partitionId].erase(eventData.source());
}

void StorageManager::do_transitionToActivePrimary(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->state() ==
                     PartitionFSM::State::e_PRIMARY_HEALED);

    StorageUtil::onPartitionPrimarySync(d_fileStores[partitionId].get(),
                                        &d_partitionInfoVec[partitionId],
                                        d_clusterData_p,
                                        d_partitionPrimaryStatusCb,
                                        partitionId,
                                        0);  // status
}

void StorageManager::do_sendPrimaryStatusAdvisory(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'

    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(eventData.source());

    const PartitionInfo& pinfo = d_partitionInfoVec[partitionId];
    BSLS_ASSERT_SAFE(pinfo.primary() ==
                     d_clusterData_p->membership().selfNode());
    BSLS_ASSERT_SAFE(pinfo.primaryStatus() ==
                     bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE);

    bmqp_ctrlmsg::ControlMessage         controlMsg;
    bmqp_ctrlmsg::PrimaryStatusAdvisory& primaryAdv =
        controlMsg.choice()
            .makeClusterMessage()
            .choice()
            .makePrimaryStatusAdvisory();
    primaryAdv.partitionId()    = partitionId;
    primaryAdv.primaryLeaseId() = pinfo.primaryLeaseId();
    primaryAdv.status()         = bmqp_ctrlmsg::PrimaryStatus::E_ACTIVE;

    fileStore(partitionId).sendMessage(controlMsg, eventData.source());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: sent primary status advisory " << controlMsg
                  << " to replica node "
                  << eventData.source()->nodeDescription() << ".";
}

void StorageManager::do_reapplyDetectSelfPrimary(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfPrimary());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Re-apply transition to primary in the Partition FSM.";

    PartitionFSMEventData eventDataOut(
        d_clusterData_p->membership().selfNode(),
        -1,  // placeholder responseId
        partitionId,
        1,
        d_partitionInfoVec[partitionId].primary(),
        d_partitionInfoVec[partitionId].primaryLeaseId());
    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REAPPLY_SELF_PRIMARY,
                             eventDataOut);
}

void StorageManager::do_reapplyDetectSelfReplica(
    BSLA_MAYBE_UNUSED PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&                     eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();

    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_partitionFSMVec[partitionId]->isSelfReplica());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Re-apply transition to replica in the Partition FSM.";

    PartitionFSMEventData eventDataOut(
        d_clusterData_p->membership().selfNode(),
        -1,  // placeholder responseId
        partitionId,
        1,
        d_partitionInfoVec[partitionId].primary(),
        d_partitionInfoVec[partitionId].primaryLeaseId());
    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REAPPLY_SELF_REPLICA,
                             eventDataOut);
}

void StorageManager::do_unsupportedPrimaryDowngrade(
    PartitionStateTableEvent::Enum eventType,
    const PartitionFSMEventData&   eventData)
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // partitionId contained in 'eventData'
    const int partitionId = eventData.partitionId();
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BSLS_ASSERT_SAFE(eventType == PartitionFSM::Event::e_DETECT_SELF_REPLICA);

    BMQTSK_ALARMLOG_ALARM("CLUSTER")
        << d_clusterData_p->identity().description() << " Partition ["
        << partitionId << "]: "
        << "Downgrade from primary to replica is **UNSUPPORTED**. Terminating "
        << "broker." << BMQTSK_ALARMLOG_END;
    mqbu::ExitUtil::terminate(mqbu::ExitCode::e_UNSUPPORTED_SCENARIO);  // EXIT
}

// PRIVATE ACCESSORS
bool StorageManager::allPartitionsAvailable() const
{
    // executed by *QUEUE_DISPATCHER* thread associated with *ANY*
    // partition

    if (d_numPartitionsRecoveredFully !=
        static_cast<int>(d_fileStores.size())) {
        return false;  // RETURN
    }

    return bsl::all_of(d_partitionInfoVec.cbegin(),
                       d_partitionInfoVec.cend(),
                       &isPrimaryActive);
}

// CREATORS
StorageManager::StorageManager(
    const mqbcfg::ClusterDefinition& clusterConfig,
    mqbi::Cluster*                   cluster,
    mqbc::ClusterData*               clusterData,
    mqbc::ClusterState*              clusterState,
    mqbi::DomainFactory*             domainFactory,
    mqbi::Dispatcher*                dispatcher,
    bsls::Types::Int64               watchdogTimeoutDuration,
    int                              watchdogNumRetries,
    const RecoveryStatusCb&          recoveryStatusCb,
    const PartitionPrimaryStatusCb&  partitionPrimaryStatusCb,
    bslma::Allocator*                allocator)
: d_allocator_p(allocator)
, d_allocators(d_allocator_p)
, d_isStarted(false)
, d_watchdogContexts(clusterConfig.partitionConfig().numPartitions(),
                     allocator)
, d_watchdogTimeoutInterval(watchdogTimeoutDuration)
, d_watchdogNumRetries(watchdogNumRetries)
, d_lowDiskspaceWarning(false)
, d_unrecognizedDomainsLock()
, d_unrecognizedDomains(allocator)
, d_domainFactory_p(domainFactory)
, d_dispatcher_p(dispatcher)
, d_cluster_p(cluster)
, d_clusterData_p(clusterData)
, d_clusterState_p(clusterState)
, d_clusterConfig(clusterConfig)
, d_fileStores(allocator)
, d_miscWorkThreadPool(1, 100, allocator)
, d_recoveryStatusCb(recoveryStatusCb)
, d_partitionPrimaryStatusCb(partitionPrimaryStatusCb)
, d_storageLockVec(allocator)
, d_storages(allocator)
, d_partitionInfoVec(allocator)
, d_partitionFSMVec(allocator)
, d_numPartitionsRecoveredFully(0)
, d_numPartitionsRecoveredQueues(0)
, d_recoveryStartTimes(allocator)
, d_nodeToPSNCtxMapVec(allocator)
, d_numReplicaDataResponsesReceivedVec(allocator)
, d_isQueueKeyInfoMapVecInitialized(false)
, d_queueKeyInfoMapVec(allocator)
, d_minimumRequiredDiskSpace(
      StorageUtil::findMinReqDiskSpace(d_clusterConfig.partitionConfig()))
, d_storageMonitorEventHandle()
, d_gcMessagesEventHandle()
, d_recoveryManager_mp()
, d_replicationFactor(0)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(allocator);
    BSLS_ASSERT_SAFE(d_clusterData_p);
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_recoveryStatusCb);
    BSLS_ASSERT_SAFE(d_partitionPrimaryStatusCb);
    BSLS_ASSERT_SAFE(d_clusterConfig.clusterAttributes().isFSMWorkflow());

    const mqbcfg::PartitionConfig& partitionCfg =
        d_clusterConfig.partitionConfig();

    for (int i = 0; i < partitionCfg.numPartitions(); ++i) {
        d_watchdogContexts[i].d_retriesRemaining = d_watchdogNumRetries;
    }
    d_unrecognizedDomains.resize(partitionCfg.numPartitions());
    d_fileStores.resize(partitionCfg.numPartitions());
    d_storages.resize(partitionCfg.numPartitions());
    d_storageLockVec.resize(partitionCfg.numPartitions());
    for (int i = 0; i < partitionCfg.numPartitions(); ++i) {
        d_storageLockVec[i].createInplace(allocator);
    }
    d_partitionInfoVec.resize(partitionCfg.numPartitions());

    d_recoveryStartTimes.resize(partitionCfg.numPartitions());
    d_nodeToPSNCtxMapVec.resize(partitionCfg.numPartitions());
    d_numReplicaDataResponsesReceivedVec.resize(partitionCfg.numPartitions());
    d_queueKeyInfoMapVec.resize(partitionCfg.numPartitions());

    for (int p = 0; p < partitionCfg.numPartitions(); p++) {
        d_partitionFSMVec.emplace_back(new (*allocator)
                                           PartitionFSM(*this, allocator),
                                       allocator);
        d_partitionFSMVec.back()->registerObserver(this);
    }

    // Set the default replication-factor to one more than half of the
    // cluster. Do this here (rather than in the initializer-list) to avoid
    // accessing 'd_cluster_p' before the above non-nullness check.
    d_replicationFactor = (d_cluster_p->netCluster().nodes().size() / 2) + 1;
}

StorageManager::~StorageManager()
{
    // NOTHING FOR NOW
}

// MANIPULATORS
//   (virtual: mqbc::PartitionFSMObserver)
void StorageManager::onTransitionToPrimaryHealed(
    int               partitionId,
    BSLA_MAYBE_UNUSED PartitionStateTableState::Enum oldState)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    onPartitionRecovery(partitionId);
}

void StorageManager::onTransitionToReplicaHealed(
    int               partitionId,
    BSLA_MAYBE_UNUSED mqbc::PartitionStateTableState::Enum oldState)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    onPartitionRecovery(partitionId);
}

void StorageManager::onTransitionOutOfHealed(
    int               partitionId,
    BSLA_MAYBE_UNUSED PartitionStateTableState::Enum oldState)
{
    // executed by *QUEUE_DISPATCHER* thread associated with 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId
                  << "]: Transitioned out of healed state '" << oldState
                  << "'.";

    --d_numPartitionsRecoveredFully;
    BSLS_ASSERT_SAFE(d_numPartitionsRecoveredFully >= 0);
}

// MANIPULATORS
int StorageManager::start(bsl::ostream& errorDescription)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    enum RcEnum {
        // Value for the various RC error categories.
        // RESERVED returned code is not used here, but kept for
        // consistency
        // with `mqbblp::StorageManager::start` return code:
        // - rc_THREAD_POOL_START_FAILURE = rc_FILE_STORE_OPEN_FAILURE
        // - rc_RESERVED                  = rc_FILE_STORE_RECOVERY_FAILURE
        // TODO: `mqbblp::StorageManager` is used in non-FSM mode only,
        // if/when
        //       we support only FSM, we can remove these RESERVED codes
        //       together with `mqbblp::StorageManager`.
        rc_SUCCESS                        = 0,
        rc_PARTITION_LOCATION_NONEXISTENT = -1,
        rc_RECOVERY_MANAGER_FAILURE       = -2,
        rc_THREAD_POOL_START_FAILURE      = -3,
        rc_RESERVED                       = -4,
        rc_NOT_ENOUGH_DISK_SPACE          = -5,
        rc_OVERFLOW_MAX_DATA_FILE_SIZE    = -6,
        rc_OVERFLOW_MAX_JOURNAL_FILE_SIZE = -7,
        rc_OVERFLOW_MAX_QLIST_FILE_SIZE   = -8
    };

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << ": Starting StorageManager";

    // For convenience:
    const mqbcfg::PartitionConfig& partitionCfg =
        d_clusterConfig.partitionConfig();

    // Validate file size limits before checking the available disk space
    if (mqbs::FileStoreProtocol::k_MAX_DATA_FILE_SIZE_HARD <
        partitionCfg.maxDataFileSize()) {
        BALL_LOG_ERROR << "Configured maxDataFileSize ("
                       << partitionCfg.maxDataFileSize()
                       << ") exceeds the protocol limit ("
                       << mqbs::FileStoreProtocol::k_MAX_DATA_FILE_SIZE_HARD
                       << ")";
        return rc_OVERFLOW_MAX_DATA_FILE_SIZE;  // RETURN
    }

    if (mqbs::FileStoreProtocol::k_MAX_JOURNAL_FILE_SIZE_HARD <
        partitionCfg.maxJournalFileSize()) {
        BALL_LOG_ERROR << "Configured maxJournalFileSize ("
                       << partitionCfg.maxJournalFileSize()
                       << ") exceeds the protocol limit ("
                       << mqbs::FileStoreProtocol::k_MAX_JOURNAL_FILE_SIZE_HARD
                       << ")";
        return rc_OVERFLOW_MAX_JOURNAL_FILE_SIZE;  // RETURN
    }

    if (mqbs::FileStoreProtocol::k_MAX_QLIST_FILE_SIZE_HARD <
        partitionCfg.maxQlistFileSize()) {
        BALL_LOG_ERROR << "Configured maxQlistFileSize ("
                       << partitionCfg.maxQlistFileSize()
                       << ") exceeds the protocol limit ("
                       << mqbs::FileStoreProtocol::k_MAX_QLIST_FILE_SIZE_HARD
                       << ")";
        return rc_OVERFLOW_MAX_QLIST_FILE_SIZE;  // RETURN
    }

    int rc = StorageUtil::validatePartitionDirectory(partitionCfg,
                                                     errorDescription);
    if (rc != rc_SUCCESS) {
        return rc * 10 + rc_PARTITION_LOCATION_NONEXISTENT;  // RETURN
    }

    rc = StorageUtil::validateDiskSpace(partitionCfg,
                                        *d_clusterData_p,
                                        d_minimumRequiredDiskSpace);
    if (rc != rc_SUCCESS) {
        return rc * 10 + rc_NOT_ENOUGH_DISK_SPACE;  // RETURN
    }

    rc = StorageUtil::assignPartitionDispatcherThreads(
        &d_miscWorkThreadPool,
        d_clusterData_p,
        *d_cluster_p,
        d_dispatcher_p,
        partitionCfg,
        &d_fileStores,
        &d_clusterData_p->blobSpPool(),
        &d_allocators,
        errorDescription,
        d_replicationFactor,
        bdlf::BindUtil::bind(&StorageManager::recoveredQueuesCb,
                             this,
                             bdlf::PlaceHolders::_1,   // partitionId
                             bdlf::PlaceHolders::_2),  // queueKeyUriMap)
        bdlf::BindUtil::bind(&StorageManager::queueCreationCb,
                             this,
                             bdlf::PlaceHolders::_1,   // partitionId
                             bdlf::PlaceHolders::_2,   // QueueUri
                             bdlf::PlaceHolders::_3,   // QueueKey
                             bdlf::PlaceHolders::_4,   // AppInfos
                             bdlf::PlaceHolders::_5),  // IsNewQueue)
        bdlf::BindUtil::bind(&StorageManager::queueDeletionCb,
                             this,
                             bdlf::PlaceHolders::_1,    // partitionId
                             bdlf::PlaceHolders::_2,    // QueueUri
                             bdlf::PlaceHolders::_3,    // QueueKey
                             bdlf::PlaceHolders::_4));  // AppKey

    if (rc != rc_SUCCESS) {
        return rc * 10 + rc_THREAD_POOL_START_FAILURE;  // RETURN
    }

    mqbs::DataStoreConfig dsCfg;
    dsCfg.setPreallocate(partitionCfg.preallocate())
        .setPrefaultPages(partitionCfg.prefaultPages())
        .setLocation(partitionCfg.location())
        .setArchiveLocation(partitionCfg.archiveLocation())
        .setNodeId(d_clusterData_p->membership().selfNode()->nodeId())
        .setMaxDataFileSize(partitionCfg.maxDataFileSize())
        .setMaxJournalFileSize(partitionCfg.maxJournalFileSize())
        .setMaxQlistFileSize(partitionCfg.maxQlistFileSize());
    // Only relevant fields of data store config are set.

    // Get named allocator from associated bmqma::CountingAllocatorStore
    bslma::Allocator* recoveryManagerAllocator = d_allocators.get(
        "RecoveryManager");

    d_recoveryManager_mp.load(new (*recoveryManagerAllocator)
                                  RecoveryManager(d_clusterConfig,
                                                  *d_clusterData_p,
                                                  dsCfg,
                                                  recoveryManagerAllocator),
                              recoveryManagerAllocator);

    rc = d_recoveryManager_mp->start(errorDescription);

    if (rc != rc_SUCCESS) {
        return rc * 10 + rc_RECOVERY_MANAGER_FAILURE;  // RETURN
    }

    for (unsigned int i = 0; i < d_fileStores.size(); ++i) {
        mqbs::FileStore* fs = d_fileStores[i].get();
        BSLS_ASSERT_SAFE(fs);

        fs->execute(bdlf::BindUtil::bind(&StorageManager::startRecoveryCb,
                                         this,
                                         static_cast<int>(i)));  // partitionId
    }

    // Schedule a periodic event (every minute) which monitors storage
    // (disk space, archive clean up, etc).
    d_clusterData_p->scheduler().scheduleRecurringEvent(
        &d_storageMonitorEventHandle,
        bsls::TimeInterval(bdlt::TimeUnitRatio::k_SECONDS_PER_MINUTE),
        bdlf::BindUtil::bind(&StorageUtil::storageMonitorCb,
                             &d_lowDiskspaceWarning,
                             &d_isStarted,
                             d_minimumRequiredDiskSpace,
                             d_clusterData_p->identity().description(),
                             d_clusterConfig.partitionConfig()));

    // Schedule a periodic event which will in turn enqueue an event in each
    // partition's dispatcher thread for GC'ing expired messages as well as
    // cleaning history.
    d_clusterData_p->scheduler().scheduleRecurringEvent(
        &d_gcMessagesEventHandle,
        bsls::TimeInterval(k_GC_MESSAGES_INTERVAL_SECONDS),
        bdlf::BindUtil::bind(&StorageManager::forceFlushFileStores, this));

    d_isStarted = true;
    return rc_SUCCESS;
}

void StorageManager::stop()
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (!d_isStarted) {
        return;  // RETURN
    }

    d_isStarted = false;

    for (size_t pid = 0; pid < d_fileStores.size(); ++pid) {
        mqbs::FileStore* fs = d_fileStores[pid].get();
        BSLS_ASSERT_SAFE(fs);

        fs->execute(
            bdlf::BindUtil::bind(&StorageUtil::clearPrimaryForPartition,
                                 fs,
                                 &d_partitionInfoVec[pid],
                                 d_clusterData_p->identity().description(),
                                 pid));
    }

    for (int p = 0; p < d_clusterConfig.partitionConfig().numPartitions();
         p++) {
        d_fileStores[p]->execute(
            bdlf::BindUtil::bind(&PartitionFSM::unregisterObserver,
                                 d_partitionFSMVec[p].get(),
                                 this));
    }

    d_clusterData_p->scheduler().cancelEventAndWait(&d_gcMessagesEventHandle);
    d_clusterData_p->scheduler().cancelEventAndWait(
        &d_storageMonitorEventHandle);
    d_recoveryManager_mp->stop();

    StorageUtil::stop(
        &d_fileStores,
        d_clusterData_p->identity().description(),
        bdlf::BindUtil::bind(&StorageManager::shutdownCb,
                             this,
                             bdlf::PlaceHolders::_1,    // partitionId
                             bdlf::PlaceHolders::_2));  // latch

    d_miscWorkThreadPool.stop();
}

void StorageManager::initializeQueueKeyInfoMap(
    const mqbc::ClusterState& clusterState)
{
    // executed by the *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    if (d_isQueueKeyInfoMapVecInitialized) {
        // Queue key info map should only be initialized once at startup.
        return;  // RETURN
    }

    for (QueueKeyInfoMapVec::iterator it = d_queueKeyInfoMapVec.begin();
         it != d_queueKeyInfoMapVec.end();
         ++it) {
        BSLS_ASSERT_SAFE(!it->get());
        it->reset(new (*d_allocator_p) QueueKeyInfoMap(d_allocator_p),
                  d_allocator_p);
    }

    // Populate 'd_queueKeyInfoMapVec' from cluster state
    for (DomainStatesCIter dscit = clusterState.domainStates().cbegin();
         dscit != clusterState.domainStates().cend();
         ++dscit) {
        for (UriToQueueInfoMapCIter cit = dscit->second->queuesInfo().cbegin();
             cit != dscit->second->queuesInfo().cend();
             ++cit) {
            BSLS_ASSERT_SAFE(cit->second);
            const ClusterStateQueueInfo& csQinfo = *(cit->second);

            mqbs::DataStoreConfigQueueInfo qinfo;
            qinfo.setCanonicalQueueUri(csQinfo.uri().asString());
            qinfo.setPartitionId(csQinfo.partitionId());
            for (AppInfosCIter appIdCit = csQinfo.appInfos().cbegin();
                 appIdCit != csQinfo.appInfos().cend();
                 ++appIdCit) {
                qinfo.addAppInfo(appIdCit->first, appIdCit->second, true);
            }

            d_queueKeyInfoMapVec.at(csQinfo.partitionId())
                ->insert(bsl::make_pair(csQinfo.key(), qinfo));
        }
    }

    d_isQueueKeyInfoMapVecInitialized = true;
}

void StorageManager::registerQueue(const bmqt::Uri&        uri,
                                   const mqbu::StorageKey& queueKey,
                                   int                     partitionId,
                                   const AppInfos&         appIdKeyPairs,
                                   mqbi::Domain*           domain)
{
    // executed by the *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(uri.isValid());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(domain);

    StorageUtil::registerQueueAsPrimary(d_cluster_p,
                                        &d_storages[partitionId],
                                        d_storageLockVec[partitionId].get(),
                                        d_fileStores[partitionId].get(),
                                        uri,
                                        queueKey,
                                        appIdKeyPairs,
                                        domain);
}

void StorageManager::unregisterQueue(const bmqt::Uri& uri, int partitionId)
{
    // executed by the *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    // Dispatch the un-registration to appropriate thread.

    bsl::shared_ptr<mqbevt::DispatcherEvent> event_sp =
        d_cluster_p->getEvent<mqbevt::DispatcherEvent>();
    (*event_sp).setCallback(
        bdlf::BindUtil::bind(&StorageUtil::unregisterQueueDispatched,
                             d_fileStores[partitionId].get(),
                             &d_storages[partitionId],
                             d_storageLockVec[partitionId].get(),
                             d_clusterData_p,
                             partitionId,
                             bsl::cref(d_partitionInfoVec[partitionId]),
                             uri));

    d_fileStores[partitionId]->dispatchEvent(
        bslmf::MovableRefUtil::move(event_sp));
}

int StorageManager::updateQueuePrimary(const bmqt::Uri& uri,
                                       int              partitionId,
                                       const AppInfos&  addedIdKeyPairs,
                                       const AppInfos&  removedIdKeyPairs)
{
    // executed by *QUEUE_DISPATCHER* thread with the specified
    // 'partitionId'

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(d_fileStores[partitionId]->inDispatcherThread());

    return StorageUtil::updateQueuePrimary(&d_storages[partitionId],
                                           d_storageLockVec[partitionId].get(),
                                           d_fileStores[partitionId].get(),
                                           uri,
                                           addedIdKeyPairs,
                                           removedIdKeyPairs);
}

void StorageManager::setPrimaryForPartition(int,
                                            mqbnet::ClusterNode*,
                                            unsigned int)
{
    // In FSM mode, d_partitionInfoVec is managed exclusively by the
    // Partition FSM's 'do_setPrimary' action.  This method must not be
    // called.
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::clearPrimaryForPartition(int                  partitionId,
                                              mqbnet::ClusterNode* primary)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(primary);
    // We always clear the primary info from ClusterState first
    BSLS_ASSERT_SAFE(
        !d_clusterState_p->partitionsInfo().at(partitionId).primaryNode());

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);

    fs->execute(bdlf::BindUtil::bind(
        &StorageManager::clearPrimaryForPartitionDispatched,
        this,
        partitionId,
        primary));
}

void StorageManager::setPrimaryStatusForPartition(
    int                                partitionId,
    bmqp_ctrlmsg::PrimaryStatus::Value value)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITION
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);

    fs->execute(bdlf::BindUtil::bind(
        &StorageManager::setPrimaryStatusForPartitionDispatched,
        this,
        partitionId,
        value));
}

void StorageManager::stopPFSMs()
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());

    for (size_t pid = 0; pid < d_fileStores.size(); pid++) {
        PartitionFSMEventData eventData(
            d_clusterData_p->membership().selfNode(),
            -1,  // placeholder requestId
            pid,
            1);
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_STOP_NODE, eventData);
    }
}

void StorageManager::detectPrimaryLossInPFSM(int partitionId)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Self Transition back to Unknown in the Partition FSM.";

    PartitionFSMEventData eventData(
        d_clusterData_p->membership().selfNode(),
        -1,  // placeholder requestId
        partitionId,
        1,
        d_clusterState_p->partitionsInfo().at(partitionId).primaryNode(),
        d_clusterState_p->partitionsInfo().at(partitionId).primaryLeaseId());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_RST_UNKNOWN, eventData);
}

void StorageManager::detectSelfPrimaryInPFSM(int                  partitionId,
                                             mqbnet::ClusterNode* primaryNode,
                                             unsigned int primaryLeaseId)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(primaryNode->nodeId() ==
                     d_clusterData_p->membership().selfNode()->nodeId());
    BSLS_ASSERT_SAFE(!d_cluster_p->isStopping());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Self Transition to Primary in the Partition FSM.";

    PartitionFSMEventData eventData(d_clusterData_p->membership().selfNode(),
                                    -1,  // placeholder requestId
                                    partitionId,
                                    1,
                                    primaryNode,
                                    primaryLeaseId);

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_DETECT_SELF_PRIMARY,
                             eventData);
}

void StorageManager::detectSelfReplicaInPFSM(int                  partitionId,
                                             mqbnet::ClusterNode* primaryNode,
                                             unsigned int primaryLeaseId)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));
    BSLS_ASSERT_SAFE(primaryNode->nodeId() !=
                     d_clusterData_p->membership().selfNode()->nodeId());
    BSLS_ASSERT_SAFE(!d_cluster_p->isStopping());

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Self Transition to Replica in the Partition FSM.";

    PartitionFSMEventData eventData(d_clusterData_p->membership().selfNode(),
                                    -1,  // placeholder requestId
                                    partitionId,
                                    1,
                                    primaryNode,
                                    primaryLeaseId);

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_DETECT_SELF_REPLICA,
                             eventData);
}

// MANIPULATORS
void StorageManager::processPrimaryStateRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::PrimaryStateRequest& primaryStateRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .primaryStateRequest();

    const int partitionId = primaryStateRequest.partitionId();
    if (partitionId < 0 ||
        partitionId >= static_cast<int>(d_fileStores.size())) {
        BALL_LOG_ERROR
            << d_clusterData_p->identity().description()
            << " Received PrimaryStateRequest: " << message << " from "
            << source->nodeDescription()
            << " with invalid partitionId.  Sending failure response.";

        bmqp_ctrlmsg::ControlMessage controlMsg;
        controlMsg.rId() = message.rId();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category()            = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()                = mqbi::ClusterErrorCode::e_NO_PARTITION;
        status.message()             = "Invalid partitionId";

        d_clusterData_p->messageTransmitter().sendMessageSafe(controlMsg,
                                                              source);
        return;  // RETURN
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received PrimaryStateRequest: " << message << " from "
                  << source->nodeDescription() << ".";

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "PrimaryStateRequest.";
        return;  // RETURN
    }

    PartitionFSMEventData eventData(
        source,
        message.rId().isNull() ? -1 : message.rId().value(),
        partitionId,
        1,
        d_clusterData_p->membership().selfNode(),  // primary
        primaryStateRequest.primaryLeaseId(),
        primaryStateRequest.latestSequenceNumber(),
        primaryStateRequest.firstSyncPointAfterRolloverSequenceNumber());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_PRIMARY_STATE_RQST,
                             eventData);
}

void StorageManager::processReplicaStateRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    const bmqp_ctrlmsg::ReplicaStateRequest& replicaStateRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaStateRequest();

    const int partitionId = replicaStateRequest.partitionId();
    if (partitionId < 0 ||
        partitionId >= static_cast<int>(d_fileStores.size())) {
        BALL_LOG_ERROR
            << d_clusterData_p->identity().description()
            << " Received ReplicaStateRequest: " << message << " from "
            << source->nodeDescription()
            << " with invalid partitionId.  Sending failure response.";

        bmqp_ctrlmsg::ControlMessage controlMsg;
        controlMsg.rId() = message.rId();

        bmqp_ctrlmsg::Status& status = controlMsg.choice().makeStatus();
        status.category()            = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
        status.code()                = mqbi::ClusterErrorCode::e_NO_PARTITION;
        status.message()             = "Invalid partitionId";

        d_clusterData_p->messageTransmitter().sendMessageSafe(controlMsg,
                                                              source);
        return;  // RETURN
    }

    BALL_LOG_INFO << d_clusterData_p->identity().description()
                  << " Partition [" << partitionId << "]: "
                  << "Received ReplicaStateRequest: " << message << " from "
                  << source->nodeDescription() << ".";

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "ReplicaStateRequest.";
        return;  // RETURN
    }

    PartitionFSMEventData eventData(
        source,
        message.rId().isNull() ? -1 : message.rId().value(),
        partitionId,
        1,
        source,
        replicaStateRequest.primaryLeaseId(),
        replicaStateRequest.latestSequenceNumber(),
        replicaStateRequest.firstSyncPointAfterRolloverSequenceNumber());

    enqueuePartitionFSMEvent(PartitionFSM::Event::e_REPLICA_STATE_RQST,
                             eventData);
}

void StorageManager::processReplicaDataRequest(
    const bmqp_ctrlmsg::ControlMessage& message,
    mqbnet::ClusterNode*                source)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(message.choice().isClusterMessageValue());
    BSLS_ASSERT_SAFE(
        message.choice().clusterMessage().choice().isPartitionMessageValue());
    BSLS_ASSERT_SAFE(message.choice()
                         .clusterMessage()
                         .choice()
                         .partitionMessage()
                         .choice()
                         .isReplicaDataRequestValue());

    const bmqp_ctrlmsg::ReplicaDataRequest& replicaDataRequest =
        message.choice()
            .clusterMessage()
            .choice()
            .partitionMessage()
            .choice()
            .replicaDataRequest();
    switch (replicaDataRequest.replicaDataType()) {
    case bmqp_ctrlmsg::ReplicaDataType::E_PULL: {
        processReplicaDataRequestPull(message, source);
    } break;  // BREAK
    case bmqp_ctrlmsg::ReplicaDataType::E_PUSH: {
        processReplicaDataRequestPush(message, source);
    } break;  // BREAK
    case bmqp_ctrlmsg::ReplicaDataType::E_DROP: {
        processReplicaDataRequestDrop(message, source);
    } break;  // BREAK
    case bmqp_ctrlmsg::ReplicaDataType::E_UNKNOWN: BSLA_FALLTHROUGH;
    default: {
        BMQTSK_ALARMLOG_ALARM("CLUSTER")
            << d_clusterData_p->identity().description()
            << ": unexpected clusterMessage:" << message
            << BMQTSK_ALARMLOG_END;
    } break;  // BREAK
    }
}

int StorageManager::configureStorage(
    bsl::ostream&                      errorDescription,
    bsl::shared_ptr<mqbi::Storage>*    out,
    const bmqt::Uri&                   uri,
    const mqbu::StorageKey&            queueKey,
    int                                partitionId,
    const bsls::Types::Int64           messageTtl,
    int                                maxDeliveryAttempts,
    const mqbconfm::StorageDefinition& storageDef)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    return StorageUtil::configureStorage(errorDescription,
                                         out,
                                         &d_storages[partitionId],
                                         d_storageLockVec[partitionId].get(),
                                         uri,
                                         queueKey,
                                         partitionId,
                                         messageTtl,
                                         maxDeliveryAttempts,
                                         storageDef);
}

void StorageManager::processStorageEvent(const mqbevt::StorageEvent& event)
{
    // executed by the cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(!d_clusterData_p->cluster().isLocal());

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!d_isStarted)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BMQ_LOGTHROTTLE_WARN
            << d_clusterData_p->identity().description()
            << " Dropping storage event as storage has been closed.";
        return;  // RETURN
    }

    mqbnet::ClusterNode* source = event.clusterNode();
    bmqp::Event          rawEvent(event.blob().get(), d_allocator_p);
    BSLS_ASSERT_SAFE(rawEvent.isStorageEvent() ||
                     rawEvent.isPartitionSyncEvent());
    // Note that DispatcherEventType::e_STORAGE may represent
    // bmqp::EventType::e_STORAGE or e_PARTITION_SYNC.

    const unsigned int pid = StorageUtil::extractPartitionId<false>(rawEvent);

    if (d_cluster_p->isStopping()) {
        BMQ_LOGTHROTTLE_WARN
            << d_clusterData_p->identity().description() << " Partition ["
            << pid
            << "]: Cluster is stopping; skipping processing of storage event.";

        return;  // RETURN
    }

    // Ensure that 'pid' is valid.
    if (pid >= d_clusterState_p->partitions().size()) {
        BMQTSK_ALARMLOG_ALARM("STORAGE")
            << d_cluster_p->description() << " Partition [" << pid << "]: "
            << "Received "
            << (rawEvent.isStorageEvent() ? "storage " : "partition-sync ")
            << "event from node " << source->nodeDescription() << " with "
            << "invalid Partition Id [" << pid << "]. Ignoring "
            << "entire storage event." << BMQTSK_ALARMLOG_END;
        return;  // RETURN
    }
    BSLS_ASSERT_SAFE(d_fileStores.size() > pid);

    PartitionFSMEventData eventData(event.clusterNode(), pid, 1, event.blob());

    if (rawEvent.isStorageEvent()) {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_LIVE_DATA, eventData);
    }
    else {
        enqueuePartitionFSMEvent(PartitionFSM::Event::e_RECOVERY_DATA,
                                 eventData);
    }
}

void StorageManager::processStorageSyncRequest(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::ControlMessage& message,
    BSLA_MAYBE_UNUSED mqbnet::ClusterNode* source)
{
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::processPartitionSyncStateRequest(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::ControlMessage& message,
    BSLA_MAYBE_UNUSED mqbnet::ClusterNode* source)
{
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::processPartitionSyncDataRequest(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::ControlMessage& message,
    BSLA_MAYBE_UNUSED mqbnet::ClusterNode* source)
{
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::processPartitionSyncDataRequestStatus(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::ControlMessage& message,
    BSLA_MAYBE_UNUSED mqbnet::ClusterNode* source)
{
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::processRecoveryEvent(
    BSLA_MAYBE_UNUSED const mqbevt::RecoveryEvent& event)
{
    BSLS_ASSERT_SAFE(false &&
                     "This method can only be invoked in non-CSL mode");
}

void StorageManager::processReceiptEvent(const bmqp::Event&   event,
                                         mqbnet::ClusterNode* source)
{
    // executed by *IO* thread

    bmqu::BlobPosition          position;
    BSLA_MAYBE_UNUSED const int rc = bmqu::BlobUtil::findOffsetSafe(
        &position,
        *event.blob(),
        sizeof(bmqp::EventHeader));
    BSLS_ASSERT_SAFE(rc == 0);

    bmqu::BlobObjectProxy<bmqp::ReplicationReceipt> receipt(
        event.blob(),
        position,
        true,    // read mode
        false);  // no write

    BSLS_ASSERT_SAFE(receipt.isSet());

    const unsigned int pid = receipt->partitionId();

    // Ensure that 'pid' is valid.
    if (pid >= d_fileStores.size()) {
        BMQTSK_ALARMLOG_ALARM("STORAGE")
            << d_cluster_p->description() << " Partition [" << pid << "]: "
            << "Received replication receipt from node "
            << source->nodeDescription() << " with invalid Partition Id ["
            << pid << "]. Ignoring receipt." << BMQTSK_ALARMLOG_END;
        return;  // RETURN
    }

    mqbs::FileStore* fs = d_fileStores[pid].get();
    BSLS_ASSERT_SAFE(fs);

    // TODO: The same event can be dispatched to the 'fs' without this
    // 'bind'
    //       (and potential heap allocation).
    fs->execute(bdlf::BindUtil::bind(&mqbs::FileStore::processReceiptEvent,
                                     fs,
                                     receipt->primaryLeaseId(),
                                     receipt->sequenceNum(),
                                     source));
}

void StorageManager::processPrimaryStatusAdvisory(
    BSLA_MAYBE_UNUSED const bmqp_ctrlmsg::PrimaryStatusAdvisory& advisory,
    BSLA_MAYBE_UNUSED mqbnet::ClusterNode* source)
{
    // executed by *CLUSTER DISPATCHER* thread

    // PRECONDITION
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());

    BSLS_ASSERT_OPT(false &&
                    "This method should only be invoked in non-FSM mode");
}

void StorageManager::processReplicaStatusAdvisory(
    int                             partitionId,
    mqbnet::ClusterNode*            source,
    bmqp_ctrlmsg::NodeStatus::Value status)
{
    // executed by *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(source);
    BSLS_ASSERT_SAFE(d_fileStores.size() > static_cast<size_t>(partitionId));

    if (d_cluster_p->isStopping()) {
        BALL_LOG_WARN << d_clusterData_p->identity().description()
                      << " Partition [" << partitionId << "]: "
                      << "Cluster is stopping; skipping processing of "
                      << "ReplicaStatusAdvisory.";
        return;  // RETURN
    }

    mqbs::FileStore* fs = d_fileStores[partitionId].get();
    BSLS_ASSERT_SAFE(fs);

    fs->execute(bdlf::BindUtil::bind(
        &StorageUtil::processReplicaStatusAdvisoryDispatched,
        d_clusterData_p,
        fs,
        partitionId,
        bsl::cref(d_partitionInfoVec[partitionId]),
        source,
        status));
}

void StorageManager::processShutdownEvent()
{
    // executed by *ANY* thread

    // Notify each partition that self is shutting down.  For all the
    // partitions for which self is replica, self will issue a syncPt and a
    // 'passive' replica status advisory.

    for (size_t i = 0; i < d_fileStores.size(); ++i) {
        mqbs::FileStore* fs = d_fileStores[i].get();

        fs->execute(bdlf::BindUtil::bind(
            &StorageManager::processShutdownEventDispatched,
            this,
            i));  // partitionId
    }
}

void StorageManager::applyForEachQueue(int                 partitionId,
                                       const QueueFunctor& functor) const
{
    // executed by the *QUEUE DISPATCHER* thread associated with
    // 'paritionId'

    // PRECONDITIONS
    const mqbs::FileStore& fs = fileStore(partitionId);
    BSLS_ASSERT_SAFE(fs.inDispatcherThread());

    if (!fs.isOpen()) {
        return;  // RETURN
    }

    fs.applyForEachQueue(functor);
}

void StorageManager::processCommand(mqbcmd::StorageResult*        result,
                                    const mqbcmd::StorageCommand& command)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());

    if (!d_isStarted) {
        result->makeError();
        result->error().message() = "StorageManager not yet started or is "
                                    "stopping.\n\n";
        return;  // RETURN
    }

    StorageUtil::processCommand(result,
                                &d_fileStores,
                                &d_storages,
                                &d_storageLockVec,
                                d_domainFactory_p,
                                &d_replicationFactor,
                                command,
                                d_clusterConfig.partitionConfig().location(),
                                d_allocator_p);
}

void StorageManager::gcUnrecognizedDomainQueues()
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());

    StorageUtil::gcUnrecognizedDomainQueues(&d_fileStores,
                                            &d_unrecognizedDomainsLock,
                                            d_unrecognizedDomains);
}

int StorageManager::purgeQueueOnDomain(mqbcmd::StorageResult* result,
                                       const bsl::string&     domainName)
{
    // executed by cluster *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_clusterData_p->cluster().inDispatcherThread());

    StorageUtil::purgeQueueOnDomain(result,
                                    domainName,
                                    &d_fileStores,
                                    &d_storages,
                                    &d_storageLockVec);

    return 0;
}

mqbs::FileStore& StorageManager::fileStore(int partitionId)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    return *d_fileStores[partitionId].get();
}

// ACCESSORS
bool StorageManager::isStorageEmpty(const bmqt::Uri& uri,
                                    int              partitionId) const
{
    // executed by the *CLUSTER DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p->inDispatcherThread());
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    return StorageUtil::isStorageEmpty(d_storageLockVec[partitionId].get(),
                                       d_storages[partitionId],
                                       uri);
}

mqbs::FileStore& StorageManager::fileStore(int partitionId) const
{
    // executed by *ANY* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    return *d_fileStores[partitionId].get();
}

const bmqp_ctrlmsg::PartitionSequenceNumber
StorageManager::getSelfFirstSyncPointAfterRolloverPSN(int partitionId) const
{
    // executed by the *QUEUE DISPATCHER* thread associated with the
    // paritionId

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_fileStores.size()));

    mqbs::FileStore* fs = d_fileStores[static_cast<size_t>(partitionId)].get();
    BSLS_ASSERT_SAFE(fs);

    // Get own first sync point after rollover PSN
    bmqp_ctrlmsg::PartitionSequenceNumber
        selfFirstSyncPointAfterRollloverSeqNum;
    if (fs->isOpen()) {
        selfFirstSyncPointAfterRollloverSeqNum =
            fs->firstSyncPointAfterRolloverSeqNum();
    }
    else {
        const int rc = d_recoveryManager_mp->recoverPSN(
            &selfFirstSyncPointAfterRollloverSeqNum,
            partitionId,
            true);
        if (rc != 0) {
            BALL_LOG_WARN << d_clusterData_p->identity().description()
                          << " Partition [" << partitionId << "]: "
                          << "Failed to recover first sync point after "
                             "rollover PSN for partition "
                          << partitionId << ". rc=" << rc;
            selfFirstSyncPointAfterRollloverSeqNum.reset();
        }
    }
    return selfFirstSyncPointAfterRollloverSeqNum;
}

}  // close package namespace
}  // close enterprise namespace
