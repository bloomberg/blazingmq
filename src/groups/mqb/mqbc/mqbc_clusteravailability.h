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

// mqbc_clusteravailability.h -*-C++-*-
#ifndef INCLUDED_MQBC_CLUSTERAVAILABILITY
#define INCLUDED_MQBC_CLUSTERAVAILABILITY

//@PURPOSE: Decide when a Raft cluster node and its partitions become active.
//
//@CLASSES:
//  mqbc::ClusterAvailability: availability decisions of a Raft node.
//
//@DESCRIPTION: This component records, from events that 'ClusterOrchestrator'
// reports:
//
//: o the CSL leader and the CSL term;
//: o whether a 'LeaderAdvisory' of the current CSL term has been applied,
//:   which makes the CSL state caught up;
//: o for each partition, the primary and the primary's leaseId (the
//:   partition's Raft term);
//: o for each partition, the leaseId applied from the CSL;
//: o for each partition, whether self has applied the first sync point of
//:   the primary's leaseId, which makes the partition caught up;
//: o for each partition, whether self, after losing primaryship, has
//:   converted its queues to remote.
//
// A partition event ('onPartitionPrimary', 'onSyncPointApplied',
// 'onQueuesConvertedToRemote') evaluates that partition.  A CSL event changes
// no partition; after a CSL event, the caller asks 'evaluate' for every
// partition.  An evaluation calls the 'ActivateCb' for each partition that
// becomes active, then the 'AvailableCb' the first time every partition is
// active.  The callbacks run inside the call that reports the event, and
// must not call this object.
//
// Losing the CSL leader, or a new CSL term, does not make an active partition
// inactive.  Only a partition activated later waits for the CSL state to be
// caught up.
//
/// Threading
///---------
// Used only by the cluster dispatcher thread.

// BDE
#include <ball_log.h>
#include <bsl_functional.h>
#include <bsl_vector.h>
#include <bslma_allocator.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_types.h>

namespace BloombergLP {
namespace mqbc {

// =========================
// class ClusterAvailability
// =========================

/// Availability decisions of a Raft cluster node.
class ClusterAvailability {
  public:
    // TYPES

    /// Called with the partition that becomes active.  Mark the partition
    /// `E_ACTIVE`.
    typedef bsl::function<void(int partitionId)> ActivateCb;

    /// Called the first time every partition is active, after the last
    /// `ActivateCb`.  Transition self to `E_AVAILABLE`.
    typedef bsl::function<void()> AvailableCb;

    /// Called, from `tick`, with a partition whose primary is self and which
    /// has not been active for `k_ACTIVATION_TIMEOUT_TICKS` calls of `tick`.
    /// Transfer partition Raft leadership.
    typedef bsl::function<void(int partitionId)> ActivationTimeoutCb;

  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBC.CLUSTERAVAILABILITY");

    // PRIVATE TYPES
    struct PartitionState {
        /// LeaseId of the primary; 0 if the partition has never had a
        /// primary.
        unsigned int d_leaseId;

        /// LeaseId applied from the CSL for the partition; 0 if none.
        unsigned int d_appliedLeaseId;

        /// `true` if the partition has a primary.
        bool d_hasPrimary;

        /// `true` if self is the primary.
        bool d_isSelfPrimary;

        /// `true` once `activate` has activated the partition for the
        /// current primary.
        bool d_isActive;

        /// LeaseId whose first sync point self applied most recently; 0 if
        /// none.
        unsigned int d_syncPointLeaseId;

        /// LeaseId of the last `onConversionToRemoteRequested` whose
        /// conversion is not done; 0 if none.
        unsigned int d_pendingConversionLeaseId;

        /// Calls of `tick` since self became the primary, while the
        /// partition is not active.
        int d_inactiveTicks;

        PartitionState();

        /// Return `true` and mark this partition, the specified
        /// `partitionId`, active if this partition is not active and can
        /// become active (`ClusterAvailability::evaluate`), given the
        /// specified `isCslCaughtUp`.  Return `false` otherwise.
        bool activate(int partitionId, bool isCslCaughtUp);
    };

    // DATA
    bsl::vector<PartitionState> d_partitions;

    ActivateCb d_activateCb;

    AvailableCb d_availableCb;

    ActivationTimeoutCb d_activationTimeoutCb;

    /// `true` if the CSL has a leader that is not stopping.
    bool d_hasCslLeader;

    /// CSL term of the last `onCslLeader`.
    bsls::Types::Uint64 d_cslTerm;

    /// CSL term of the last current-term `LeaderAdvisory` applied, or 0.
    /// Applying an entry of the current term applies every entry before it
    /// (Raft 5.4.2), so the CSL state is caught up for as long as the term
    /// stays the same.
    bsls::Types::Uint64 d_activeTerm;

    /// `true` once `d_availableCb` has been called.
    bool d_isAvailable;

    // NOT IMPLEMENTED
    ClusterAvailability(const ClusterAvailability&);
    ClusterAvailability& operator=(const ClusterAvailability&);

    // PRIVATE MANIPULATORS

    /// Call `d_activateCb` with the specified `partitionId` if that
    /// partition becomes active, then `updateAvailability`.
    void evaluatePartition(int partitionId);

    /// Call `d_availableCb` if every partition is active for the first
    /// time.
    void updateAvailability();

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(ClusterAvailability,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Create an object for the specified `numPartitions`, using the
    /// optionally specified `allocator`.  The callbacks are set by
    /// `setCallbacks`, before the first event.
    explicit ClusterAvailability(int               numPartitions,
                                 bslma::Allocator* allocator = 0);

    // MANIPULATORS

    /// Set the callbacks to the specified `activateCb`, `availableCb` and
    /// `activationTimeoutCb`.
    void setCallbacks(const ActivateCb&          activateCb,
                      const AvailableCb&         availableCb,
                      const ActivationTimeoutCb& activationTimeoutCb);

    /// Count one call for each partition whose primary is self and which is
    /// not active.  Call `d_activationTimeoutCb` for a partition whose count
    /// reaches `k_ACTIVATION_TIMEOUT_TICKS`, and restart its count.
    void tick();

    /// Record the CSL leader and the CSL term: the specified `hasLeader`
    /// tells whether the CSL has a leader, and the specified `term` is the
    /// CSL term.
    void onCslLeader(bool hasLeader, bsls::Types::Uint64 term);

    /// Record that the CSL leader is stopping.  The CSL state is not caught
    /// up until the next `onCslLeader`.
    void onCslLeaderStopping();

    /// Record that self has applied a `LeaderAdvisory` whose CSL entry has
    /// the CSL term of the last `onCslLeader`, which makes the CSL state
    /// caught up.  The caller does not report an entry of another term:
    /// applying it does not apply every entry of the current term (Raft
    /// 5.4.2).
    void onLeaderAdvisoryApplied();

    /// Record the primary of the specified `partitionId` with the specified
    /// `leaseId`; the specified `isSelf` tells whether self is the primary.
    /// The partition is not active.  Then evaluate the partition
    /// (`evaluate`).
    void
    onPartitionPrimary(int partitionId, unsigned int leaseId, bool isSelf);

    /// Record that the specified `partitionId` has no primary.  The
    /// partition is not active.
    void onPartitionNoPrimary(int partitionId);

    /// Record the specified `leaseId` applied from the CSL for the specified
    /// `partitionId`, unless `leaseId` is lower than the leaseId applied
    /// before.  Do not evaluate the partition.
    void setAppliedLeaseId(int partitionId, unsigned int leaseId);

    /// Record that self has applied the first sync point of the specified
    /// `leaseId` on the specified `partitionId`.  Then evaluate the partition
    /// (`evaluate`).
    void onSyncPointApplied(int partitionId, unsigned int leaseId);

    /// Record that self, having lost primaryship of the specified
    /// `partitionId`, has asked to convert its queues of that partition to
    /// remote, at the specified `leaseId`.  The partition does not become
    /// active until `onQueuesConvertedToRemote` with the same `leaseId`.
    void onConversionToRemoteRequested(int partitionId, unsigned int leaseId);

    /// Record that self has converted its queues of the specified
    /// `partitionId` to remote, as asked at the specified `leaseId`.  Ignore
    /// a `leaseId` other than the one of the last
    /// `onConversionToRemoteRequested`: a later request is still pending.
    /// Then evaluate the partition (`evaluate`).
    void onQueuesConvertedToRemote(int partitionId, unsigned int leaseId);

    /// Evaluate every partition: call `d_activateCb` for each partition
    /// that becomes active, then `d_availableCb` if every partition is
    /// active for the first time.  An inactive partition with a primary
    /// becomes active once:
    ///
    /// 1. self has converted its queues of the partition to remote, if
    ///    asked (`onConversionToRemoteRequested`).  This is to avoid
    ///    reopening those queues on the new primary before
    ///    `ClusterQueueHelper` has the counts of their handles;
    /// 2. the CSL state is caught up.  This is to avoid serving queue
    ///    reopens against a partly applied cluster state (creating
    ///    conflicting queue and app keys);
    /// 3. self has applied the primary's leaseId from the CSL
    ///    (`setAppliedLeaseId`).  This is to avoid conforming and serving the
    ///    partition before self has applied the CSL entries proposed ahead of
    ///    the `PartitionPrimaryAdvisory` carrying that leaseId (a queue
    ///    unassignment requested under the prior leaseId, or a queue
    ///    assignment whose storage the prior primary created);
    /// 4. if self is the primary, self has applied the first sync point of
    ///    the primary's leaseId.  This is to avoid serving reopens before
    ///    self has applied the entries inherited from the prior term.
    void evaluate();

    // ACCESSORS

    /// Return `true` if the CSL has a leader that is not stopping, and a
    /// `LeaderAdvisory` of the current CSL term has been applied.
    bool isCslCaughtUp() const;

    /// Return `true` if the specified `partitionId` is active.
    bool isActive(int partitionId) const;

    /// Return the leaseId of the last `onPartitionPrimary` for the specified
    /// `partitionId`, or 0 if there was none.
    unsigned int leaseId(int partitionId) const;

    /// Return the highest leaseId applied from the CSL for the specified
    /// `partitionId` (`setAppliedLeaseId`), or 0 if there was none.
    unsigned int appliedLeaseId(int partitionId) const;
};

}  // close package namespace
}  // close enterprise namespace

#endif
