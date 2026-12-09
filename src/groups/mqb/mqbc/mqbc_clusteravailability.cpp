// Copyright 2026 Bloomberg Finance L.P.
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

// mqbc_clusteravailability.cpp -*-C++-*-
#include <mqbc_clusteravailability.h>

// BDE
#include <bsls_assert.h>

namespace BloombergLP {
namespace mqbc {

namespace {

/// Calls of `ClusterAvailability::tick` a partition whose primary is self
/// stays not active before `ClusterAvailability::tick` calls the
/// `ActivationTimeoutCb`.
const int k_ACTIVATION_TIMEOUT_TICKS = 10;

}  // close unnamed namespace

// -------------------------------------------
// struct ClusterAvailability::PartitionState
// -------------------------------------------

ClusterAvailability::PartitionState::PartitionState()
: d_leaseId(0)
, d_appliedLeaseId(0)
, d_hasPrimary(false)
, d_isSelfPrimary(false)
, d_isActive(false)
, d_syncPointLeaseId(0)
, d_pendingConversionLeaseId(0)
, d_inactiveTicks(0)
{
    // NOTHING
}

bool ClusterAvailability::PartitionState::activate(int  partitionId,
                                                   bool isCslCaughtUp)
{
    if (d_isActive) {
        return false;  // RETURN
    }

    const char* waitReason = 0;
    if (!d_hasPrimary || 0 == d_leaseId) {
        waitReason = "no leader";
    }
    else if (0 != d_pendingConversionLeaseId) {
        waitReason = "queues not converted to remote";
    }
    else if (!isCslCaughtUp) {
        waitReason = "CSL not caught up";
    }
    else if (d_appliedLeaseId != d_leaseId) {
        waitReason = "leaseId not applied";
    }
    else if (d_isSelfPrimary && d_syncPointLeaseId != d_leaseId) {
        waitReason = "sync point not applied";
    }

    if (waitReason) {
        BALL_LOG_INFO << "Partition " << partitionId
                      << " not activated: " << waitReason
                      << " (primaryLeaseId=" << (d_hasPrimary ? d_leaseId : 0)
                      << ", appliedLeaseId=" << d_appliedLeaseId
                      << ", syncPointLeaseId=" << d_syncPointLeaseId << ")";
        return false;  // RETURN
    }

    d_isActive = true;

    return true;
}

// -------------------------
// class ClusterAvailability
// -------------------------

// PRIVATE MANIPULATORS
void ClusterAvailability::evaluatePartition(int partitionId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    if (d_partitions[partitionId].activate(partitionId, isCslCaughtUp())) {
        d_activateCb(partitionId);
    }

    updateAvailability();
}

void ClusterAvailability::updateAvailability()
{
    if (d_isAvailable) {
        return;  // RETURN
    }

    for (bsl::size_t pid = 0; pid < d_partitions.size(); ++pid) {
        if (!d_partitions[pid].d_isActive) {
            return;  // RETURN
        }
    }

    d_isAvailable = true;
    d_availableCb();
}

// CREATORS
ClusterAvailability::ClusterAvailability(int               numPartitions,
                                         bslma::Allocator* allocator)
: d_partitions(numPartitions, PartitionState(), allocator)
, d_activateCb(bsl::allocator_arg, allocator)
, d_availableCb(bsl::allocator_arg, allocator)
, d_activationTimeoutCb(bsl::allocator_arg, allocator)
, d_hasCslLeader(false)
, d_cslTerm(0)
, d_activeTerm(0)
, d_isAvailable(false)
{
    BSLS_ASSERT_SAFE(0 <= numPartitions);
}

// MANIPULATORS
void ClusterAvailability::setCallbacks(
    const ActivateCb&          activateCb,
    const AvailableCb&         availableCb,
    const ActivationTimeoutCb& activationTimeoutCb)
{
    BSLS_ASSERT_SAFE(activateCb);
    BSLS_ASSERT_SAFE(availableCb);
    BSLS_ASSERT_SAFE(activationTimeoutCb);

    d_activateCb          = activateCb;
    d_availableCb         = availableCb;
    d_activationTimeoutCb = activationTimeoutCb;
}

void ClusterAvailability::tick()
{
    for (bsl::size_t pid = 0; pid < d_partitions.size(); ++pid) {
        PartitionState& state = d_partitions[pid];
        if (!state.d_hasPrimary || !state.d_isSelfPrimary ||
            state.d_isActive) {
            state.d_inactiveTicks = 0;
            continue;  // CONTINUE
        }

        if (++state.d_inactiveTicks >= k_ACTIVATION_TIMEOUT_TICKS) {
            state.d_inactiveTicks = 0;
            d_activationTimeoutCb(static_cast<int>(pid));
        }
    }
}

void ClusterAvailability::onCslLeader(bool hasLeader, bsls::Types::Uint64 term)
{
    d_hasCslLeader = hasLeader;
    d_cslTerm      = term;
}

void ClusterAvailability::onCslLeaderStopping()
{
    d_hasCslLeader = false;
}

void ClusterAvailability::onLeaderAdvisoryApplied()
{
    d_activeTerm = d_cslTerm;
}

void ClusterAvailability::onPartitionPrimary(int          partitionId,
                                             unsigned int leaseId,
                                             bool         isSelf)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    PartitionState& state = d_partitions[partitionId];
    state.d_leaseId       = leaseId;
    state.d_hasPrimary    = true;
    state.d_isSelfPrimary = isSelf;
    state.d_isActive      = false;
    state.d_inactiveTicks = 0;

    evaluatePartition(partitionId);
}

void ClusterAvailability::onPartitionNoPrimary(int partitionId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    PartitionState& state = d_partitions[partitionId];
    state.d_hasPrimary    = false;
    state.d_isSelfPrimary = false;
    state.d_isActive      = false;
}

void ClusterAvailability::setAppliedLeaseId(int          partitionId,
                                            unsigned int leaseId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    PartitionState& state = d_partitions[partitionId];
    // Ignore a lower leaseId: a CSL leader whose partition Raft was behind
    // proposed it.  This is to avoid lowering the leaseId applied from the
    // CSL.
    if (leaseId > state.d_appliedLeaseId) {
        state.d_appliedLeaseId = leaseId;
    }
}

void ClusterAvailability::onSyncPointApplied(int          partitionId,
                                             unsigned int leaseId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    d_partitions[partitionId].d_syncPointLeaseId = leaseId;

    evaluatePartition(partitionId);
}

void ClusterAvailability::onConversionToRemoteRequested(int partitionId,
                                                        unsigned int leaseId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));
    BSLS_ASSERT_SAFE(0 != leaseId);

    d_partitions[partitionId].d_pendingConversionLeaseId = leaseId;
}

void ClusterAvailability::onQueuesConvertedToRemote(int          partitionId,
                                                    unsigned int leaseId)
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    PartitionState& state = d_partitions[partitionId];
    if (leaseId == state.d_pendingConversionLeaseId) {
        state.d_pendingConversionLeaseId = 0;
    }

    evaluatePartition(partitionId);
}

void ClusterAvailability::evaluate()
{
    const bool isCaughtUp = isCslCaughtUp();
    for (bsl::size_t pid = 0; pid < d_partitions.size(); ++pid) {
        const int partitionId = static_cast<int>(pid);
        if (d_partitions[pid].activate(partitionId, isCaughtUp)) {
            d_activateCb(partitionId);
        }
    }

    updateAvailability();
}

// ACCESSORS
bool ClusterAvailability::isCslCaughtUp() const
{
    return d_hasCslLeader && 0 != d_activeTerm && d_activeTerm == d_cslTerm;
}

bool ClusterAvailability::isActive(int partitionId) const
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    return d_partitions[partitionId].d_isActive;
}

unsigned int ClusterAvailability::leaseId(int partitionId) const
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    return d_partitions[partitionId].d_leaseId;
}

unsigned int ClusterAvailability::appliedLeaseId(int partitionId) const
{
    BSLS_ASSERT_SAFE(0 <= partitionId &&
                     partitionId < static_cast<int>(d_partitions.size()));

    return d_partitions[partitionId].d_appliedLeaseId;
}

}  // close package namespace
}  // close enterprise namespace
