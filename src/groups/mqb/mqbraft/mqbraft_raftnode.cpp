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

// mqbraft_raftnode.cpp -*-C++-*-
#include <mqbraft_raftnode.h>

// BDE
#include <ball_log.h>
#include <bdlb_print.h>
#include <bsl_algorithm.h>
#include <bsl_cstdlib.h>
#include <bsls_assert.h>

namespace BloombergLP {
namespace mqbraft {

// ==============
// class RaftNode
// ==============

const int                 RaftNode::k_INVALID_NODE_ID;
const bsls::Types::Uint64 RaftNode::k_INVALID_TERM;

// ===============
// struct RaftState
// ===============

bsl::ostream& RaftState::print(bsl::ostream&   stream,
                               RaftState::Enum value,
                               int             level,
                               int             spacesPerLevel)
{
    bdlb::Print::indent(stream, level, spacesPerLevel);
    stream << toAscii(value);
    if (spacesPerLevel >= 0) {
        stream << '\n';
    }
    return stream;
}

const char* RaftState::toAscii(RaftState::Enum value)
{
#define CASE(X)                                                               \
    case e_##X: return #X;

    switch (value) {
        CASE(FOLLOWER)
        CASE(PRE_CANDIDATE)
        CASE(CANDIDATE)
        CASE(LEADER)
    default: return "(* UNKNOWN *)";
    }

#undef CASE
}

bsl::ostream& operator<<(bsl::ostream& stream, RaftState::Enum value)
{
    return RaftState::print(stream, value, 0, -1);
}

// =================
// struct ElectionMode
// =================

const char* ElectionMode::toAscii(ElectionMode::Enum value)
{
#define CASE(X)                                                               \
    case e_##X: return #X;

    switch (value) {
        CASE(NORMAL)
        CASE(FORCE)
        CASE(NEVER)
    default: return "(* UNKNOWN *)";
    }

#undef CASE
}

bsl::ostream& operator<<(bsl::ostream& stream, ElectionMode::Enum value)
{
    return stream << ElectionMode::toAscii(value);
}

// =====================
// struct RaftMessageType
// =====================

bsl::ostream& RaftMessageType::print(bsl::ostream&         stream,
                                     RaftMessageType::Enum value,
                                     int                   level,
                                     int                   spacesPerLevel)
{
    bdlb::Print::indent(stream, level, spacesPerLevel);
    stream << toAscii(value);
    if (spacesPerLevel >= 0) {
        stream << '\n';
    }
    return stream;
}

const char* RaftMessageType::toAscii(RaftMessageType::Enum value)
{
#define CASE(X)                                                               \
    case e_##X: return #X;

    switch (value) {
        CASE(REQUEST_VOTE)
        CASE(REQUEST_VOTE_RESP)
        CASE(APPEND_ENTRIES)
        CASE(APPEND_ENTRIES_RESP)
        CASE(INSTALL_SNAPSHOT)
        CASE(INSTALL_SNAPSHOT_RESP)
        CASE(TIMEOUT_NOW)
    default: return "(* UNKNOWN *)";
    }

#undef CASE
}

bsl::ostream& operator<<(bsl::ostream& stream, RaftMessageType::Enum value)
{
    return RaftMessageType::print(stream, value, 0, -1);
}

// ====================
// struct RaftNodeOutput
// ====================

// MANIPULATORS
RaftNodeOutput* RaftNodeOutput::addNested()
{
    if (d_numNested == d_nested.size()) {
        bslma::Allocator* allocator = d_nested.get_allocator().mechanism();
        bsl::shared_ptr<RaftNodeOutput> nested;
        nested.createInplace(allocator, allocator);
        d_nested.push_back(nested);
    }

    // Every output past the first 'd_numNested' is already empty: 'reset'
    // empties each output it stops using.
    return d_nested[d_numNested++].get();
}

void RaftNodeOutput::reset()
{
    d_messages.clear();
    d_committed.clear();
    d_leaderChanged          = false;
    d_hasInstallSnapshot     = false;
    d_lostLeadership         = false;
    d_hasMoreToApply         = false;
    d_persistentStateChanged = false;
    d_installSnapshot        = RaftMessage();
    d_isDispatching          = false;

    for (bsl::size_t i = 0; i < d_numNested; ++i) {
        d_nested[i]->reset();
    }
    d_numNested = 0;
}

// =============
// class RaftLog
// =============

RaftLog::~RaftLog()
{
}

// =========================
// struct RaftNode::PeerState
// =========================

RaftNode::PeerState::PeerState(bslma::Allocator* allocator)
: d_name(allocator)
, d_isAvailable(true)
{
    reset(0);
}

RaftNode::PeerState::PeerState(const bsl::string_view& name,
                               bslma::Allocator*       allocator)
: d_name(name, allocator)
, d_snapshotForced(false)
, d_isAvailable(true)
{
    reset(0);
}

RaftNode::PeerState::PeerState(const PeerState&  other,
                               bslma::Allocator* allocator)
: d_name(other.d_name, allocator)
, d_nextIndex(other.d_nextIndex)
, d_matchIndex(other.d_matchIndex)
, d_snapshotPending(other.d_snapshotPending)
, d_snapshotPendingTicks(other.d_snapshotPendingTicks)
, d_snapshotPendingIndex(other.d_snapshotPendingIndex)
, d_snapshotPendingTerm(other.d_snapshotPendingTerm)
, d_needsSnapshot(other.d_needsSnapshot)
, d_snapshotForced(other.d_snapshotForced)
, d_probing(other.d_probing)
, d_probeSent(other.d_probeSent)
, d_stalledTicks(other.d_stalledTicks)
, d_sentCommit(other.d_sentCommit)
, d_isAvailable(other.d_isAvailable)
{
}

void RaftNode::PeerState::reset(bsls::Types::Uint64 nextIndex)
{
    d_nextIndex            = nextIndex;
    d_matchIndex           = 0;
    d_snapshotPending      = false;
    d_snapshotPendingTicks = 0;
    d_snapshotPendingIndex = 0;
    d_snapshotPendingTerm  = 0;
    d_needsSnapshot        = false;
    // The peer's match index is unknown until it accepts something.
    d_probing      = true;
    d_probeSent    = false;
    d_stalledTicks = 0;
    d_sentCommit   = 0;
}

// ==============
// class RaftNode
// ==============

// CREATORS
RaftNode::RaftNode(const RaftNodeConfig& config,
                   RaftLog*              log,
                   bslma::Allocator*     allocator)
: d_config(config, allocator)
, d_log_p(log)
, d_currentTerm(0)
, d_votedFor(k_INVALID_NODE_ID)
, d_state(RaftState::e_FOLLOWER)
, d_leaderId(k_INVALID_NODE_ID)
, d_commitIndex(0)
, d_lastAppliedCommit(0)
, d_votesReceived(allocator)
, d_electionTicks(0)
, d_electionTimeout(0)
, d_peerStates(allocator)
, d_heartbeatTicks(0)
, d_heartbeatDue(false)
, d_appendsSinceFlush(0)
, d_matchIndices(allocator)
, d_transferTargetId(k_INVALID_NODE_ID)
, d_transferTicks(0)
, d_electionMode(ElectionMode::e_NORMAL)
, d_output(allocator)
, d_allocator_p(bslma::Default::allocator(allocator))
{
    BSLS_ASSERT_SAFE(log);
    BSLS_ASSERT_SAFE(config.d_selfId != k_INVALID_NODE_ID);
    // Note: 'config.d_peers' may be empty -- a single-node cluster has no
    // peers and elects itself (see 'maybeCompleteElection').
    BSLS_ASSERT_SAFE(config.d_electionTimeoutMin > 0);
    BSLS_ASSERT_SAFE(config.d_electionTimeoutMax >=
                     config.d_electionTimeoutMin);
    BSLS_ASSERT_SAFE(config.d_heartbeatInterval > 0);

    // Each peer's name is copied into its 'PeerState' here, so 'nodeName'
    // resolves an id through the same map the replication state lives in.
    for (bsl::vector<RaftNodeInfo>::const_iterator it =
             d_config.d_peers.begin();
         it != d_config.d_peers.end();
         ++it) {
        if (it->d_id != d_config.d_selfId) {
            d_peerStates.insert(
                bsl::make_pair(it->d_id, PeerState(it->d_name, allocator)));
        }
    }

    resetElectionTimer();
}

// PRIVATE MANIPULATORS
void RaftNode::resetElectionTimer()
{
    int range = d_config.d_electionTimeoutMax - d_config.d_electionTimeoutMin +
                1;
    d_electionTimeout = d_config.d_electionTimeoutMin + (bsl::rand() % range);
    d_electionTicks   = 0;
}

void RaftNode::becomeFollower(RaftNodeOutput*     output,
                              bsls::Types::Uint64 term,
                              int                 leaderId)
{
    BSLS_ASSERT_SAFE(output);
    // This is the only place the term changes on the way down, and it never
    // goes back: a caller reaches here on a higher term, or on this one with
    // a role to give up.
    BSLS_ASSERT_SAFE(term >= d_currentTerm);

    // Reported here rather than by each caller: one of the three used to
    // forget, and the term is the partition's leaseId, so a missed report
    // leaves the rest of the broker on a stale one.  This is also the only
    // exit from leader, so it is where losing leadership is known.
    if (d_state == RaftState::e_LEADER) {
        output->d_lostLeadership = true;
    }

    if (term > d_currentTerm) {
        d_votedFor = k_INVALID_NODE_ID;
    }

    if (d_currentTerm != term) {
        d_currentTerm                    = term;
        output->d_leaderChanged          = true;
        output->d_persistentStateChanged = true;
    }

    d_state = RaftState::e_FOLLOWER;

    if (d_leaderId != leaderId) {
        d_leaderId              = leaderId;
        output->d_leaderChanged = true;
    }

    d_votesReceived.clear();
    d_transferTargetId = k_INVALID_NODE_ID;
    d_transferTicks    = 0;
    resetElectionTimer();

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") became FOLLOWER in term "
                  << d_currentTerm << ", leader=" << nodeName(d_leaderId);
}

void RaftNode::becomeCandidate(RaftNodeOutput* output, bool preVote)
{
    BSLS_ASSERT_SAFE(output);

    if (!preVote) {
        // A new election's term must exceed every term in the log.
        // 'initRecoveredState' cannot always supply it: at start the log's
        // backing files are not mapped yet, so 'lastTerm()' reads 0 and this
        // node would otherwise re-elect itself in a term a previous
        // incarnation already used.
        const bsls::Types::Uint64 lastLogTerm = d_log_p->lastTerm();
        if (lastLogTerm > d_currentTerm) {
            d_currentTerm = lastLogTerm;
        }
        d_currentTerm++;
        d_votedFor                       = d_config.d_selfId;
        d_state                          = RaftState::e_CANDIDATE;
        output->d_persistentStateChanged = true;

        // Only a real candidacy abandons the leader.  A pre-vote asks whether
        // a term change *would* be supported and leaves the term alone (Raft
        // 9.6), so clearing the leader there would report a leaderless epoch
        // under an unchanged term -- and the term is the partition's leaseId,
        // which the reopen logic reads as one continuous primary epoch.  Peers
        // deny the pre-vote for their own sticky leader anyway, so that would
        // drop a leader for a round this node is about to lose.  A won
        // pre-vote re-enters here with 'preVote == false'.
        d_leaderId              = k_INVALID_NODE_ID;
        output->d_leaderChanged = true;
    }
    else {
        d_state = RaftState::e_PRE_CANDIDATE;
    }

    d_votesReceived.clear();
    d_votesReceived.insert(d_config.d_selfId);
    resetElectionTimer();

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") became "
                  << (preVote ? "PRE_CANDIDATE" : "CANDIDATE") << " in term "
                  << (preVote ? d_currentTerm + 1 : d_currentTerm);

    bsls::Types::Uint64 requestTerm = preVote ? d_currentTerm + 1
                                              : d_currentTerm;

    for (bsl::vector<RaftNodeInfo>::const_iterator it =
             d_config.d_peers.begin();
         it != d_config.d_peers.end();
         ++it) {
        if (it->d_id == d_config.d_selfId) {
            continue;
        }

        RaftMessage msg(d_allocator_p);
        msg.d_type              = RaftMessageType::e_REQUEST_VOTE;
        msg.d_term              = requestTerm;
        msg.d_sourceNodeId      = d_config.d_selfId;
        msg.d_destinationNodeId = it->d_id;
        msg.d_lastLogIndex      = d_log_p->lastIndex();
        msg.d_lastLogTerm       = d_log_p->lastTerm();
        msg.d_preVote           = preVote;

        output->d_messages.push_back(msg);
    }
}

void RaftNode::becomeLeader(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);

    d_state                 = RaftState::e_LEADER;
    d_leaderId              = d_config.d_selfId;
    d_transferTargetId      = k_INVALID_NODE_ID;
    d_transferTicks         = 0;
    output->d_leaderChanged = true;

    bsls::Types::Uint64 nextIdx = d_log_p->lastIndex() + 1;

    for (bsl::unordered_map<int, PeerState>::iterator it =
             d_peerStates.begin();
         it != d_peerStates.end();
         ++it) {
        it->second.reset(nextIdx);
        it->second.d_snapshotForced = false;
    }

    d_heartbeatTicks = 0;

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") became LEADER in term " << d_currentTerm
                  << " with log lastIndex=" << d_log_p->lastIndex()
                  << ", lastTerm=" << d_log_p->lastTerm()
                  << ", commitIndex=" << d_commitIndex
                  << ", peers=" << d_peerStates.size()
                  << " (no become-leader no-op appended)";

    // Assert leadership at the next round even though no peer is owed
    // anything yet; the round itself runs when the caller flushes.
    d_heartbeatDue = true;
}

void RaftNode::handleRequestVote(RaftNodeOutput*    output,
                                 const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    bool grant = false;

    if (msg.d_preVote) {
        // Pre-vote: check if we WOULD vote, without changing state.
        // Reject if we have a leader (sticky leader).
        if (d_leaderId != k_INVALID_NODE_ID &&
            d_state == RaftState::e_FOLLOWER) {
            grant = false;
        }
        else if (msg.d_term <= d_currentTerm) {
            grant = false;
        }
        else {
            grant = isLogUpToDate(msg.d_lastLogTerm, msg.d_lastLogIndex);
        }
    }
    else {
        if (msg.d_term > d_currentTerm) {
            becomeFollower(output, msg.d_term, k_INVALID_NODE_ID);
        }

        if (msg.d_term < d_currentTerm) {
            grant = false;
        }
        else if (d_votedFor == k_INVALID_NODE_ID ||
                 d_votedFor == msg.d_sourceNodeId) {
            grant = isLogUpToDate(msg.d_lastLogTerm, msg.d_lastLogIndex);
            if (grant) {
                if (d_votedFor != msg.d_sourceNodeId) {
                    d_votedFor                       = msg.d_sourceNodeId;
                    output->d_persistentStateChanged = true;
                }
                resetElectionTimer();
            }
        }
    }

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") [term " << d_currentTerm << "] "
                  << (grant ? "GRANTS" : "DENIES") << " "
                  << (msg.d_preVote ? "pre-vote" : "vote") << " to "
                  << nodeName(msg.d_sourceNodeId)
                  << " (candidateTerm=" << msg.d_term << ", candidateLastLog=["
                  << msg.d_lastLogIndex << "," << msg.d_lastLogTerm
                  << "], myLastLog=[" << d_log_p->lastIndex() << ","
                  << d_log_p->lastTerm()
                  << "], votedFor=" << nodeName(d_votedFor) << ")";

    RaftMessage resp(d_allocator_p);
    resp.d_type              = RaftMessageType::e_REQUEST_VOTE_RESP;
    resp.d_term              = msg.d_preVote ? msg.d_term : d_currentTerm;
    resp.d_sourceNodeId      = d_config.d_selfId;
    resp.d_destinationNodeId = msg.d_sourceNodeId;
    resp.d_success           = grant;
    resp.d_preVote           = msg.d_preVote;

    output->d_messages.push_back(resp);
}

void RaftNode::handleRequestVoteResp(RaftNodeOutput*    output,
                                     const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    if (msg.d_preVote) {
        if (d_state != RaftState::e_PRE_CANDIDATE) {
            return;
        }
        if (msg.d_term != d_currentTerm + 1) {
            return;
        }
    }
    else {
        if (d_state != RaftState::e_CANDIDATE) {
            return;
        }
        if (msg.d_term != d_currentTerm) {
            return;
        }
    }

    if (msg.d_success) {
        d_votesReceived.insert(msg.d_sourceNodeId);
    }

    maybeCompleteElection(output, msg.d_preVote);
}

void RaftNode::maybeCompleteElection(RaftNodeOutput* output, bool preVote)
{
    BSLS_ASSERT_SAFE(output);

    if (static_cast<int>(d_votesReceived.size()) < quorum()) {
        return;  // RETURN
    }

    if (preVote) {
        // Won the pre-vote round; begin the real election.  'becomeCandidate'
        // re-seeds 'd_votesReceived' with just the self vote, so re-evaluate:
        // in a single-node cluster the real round is also immediately decided,
        // while in a multi-node cluster this returns to await vote responses.
        becomeCandidate(output, false);
        maybeCompleteElection(output, false);
    }
    else {
        becomeLeader(output);
    }
}

void RaftNode::handleAppendEntries(RaftNodeOutput*    output,
                                   const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    if (msg.d_term < d_currentTerm) {
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") [term " << d_currentTerm
                      << "] REJECT AppendEntries (stale term) from "
                      << nodeName(msg.d_sourceNodeId)
                      << ", msgTerm=" << msg.d_term;
        RaftMessage resp(d_allocator_p);
        resp.d_type              = RaftMessageType::e_APPEND_ENTRIES_RESP;
        resp.d_term              = d_currentTerm;
        resp.d_sourceNodeId      = d_config.d_selfId;
        resp.d_destinationNodeId = msg.d_sourceNodeId;
        resp.d_success           = false;
        resp.d_matchIndex        = 0;
        resp.d_rejectedIndex     = msg.d_prevLogIndex;
        output->d_messages.push_back(resp);
        return;
    }

    if (msg.d_term > d_currentTerm || d_state != RaftState::e_FOLLOWER) {
        becomeFollower(output, msg.d_term, msg.d_sourceNodeId);
    }

    if (d_leaderId != msg.d_sourceNodeId) {
        d_leaderId              = msg.d_sourceNodeId;
        output->d_leaderChanged = true;
    }

    resetElectionTimer();

    // Log consistency check
    if (msg.d_prevLogIndex > 0) {
        if (msg.d_prevLogIndex > d_log_p->lastIndex()) {
            BALL_LOG_INFO << "[partition " << d_config.d_partitionId
                          << "] self(" << selfName() << ") [term "
                          << d_currentTerm
                          << "] REJECT AppendEntries (log gap) from "
                          << nodeName(msg.d_sourceNodeId)
                          << ", prevLogIndex=" << msg.d_prevLogIndex
                          << " > myLastIndex=" << d_log_p->lastIndex();

            RaftMessage resp(d_allocator_p);
            resp.d_type              = RaftMessageType::e_APPEND_ENTRIES_RESP;
            resp.d_term              = d_currentTerm;
            resp.d_sourceNodeId      = d_config.d_selfId;
            resp.d_destinationNodeId = msg.d_sourceNodeId;
            resp.d_success           = false;
            resp.d_matchIndex        = d_log_p->lastIndex();
            resp.d_rejectedIndex     = msg.d_prevLogIndex;
            output->d_messages.push_back(resp);
            return;
        }

        if (msg.d_prevLogIndex < d_log_p->snapshotIndex()) {
            // 'prevLogIndex' is compacted, so its term is unknown.  Reject
            // without truncating: the leader resends from this node's last
            // index.  This is to avoid truncating committed entries (a CSL
            // follower compacts at its own commit index, so a message the
            // leader sent earlier can arrive after the compaction).
            BALL_LOG_INFO << "[partition " << d_config.d_partitionId
                          << "] self(" << selfName() << ") [term "
                          << d_currentTerm
                          << "] REJECT AppendEntries (compacted prevLogIndex) "
                          << "from " << nodeName(msg.d_sourceNodeId)
                          << ", prevLogIndex=" << msg.d_prevLogIndex
                          << " < snapshotIndex=" << d_log_p->snapshotIndex();

            RaftMessage resp(d_allocator_p);
            resp.d_type              = RaftMessageType::e_APPEND_ENTRIES_RESP;
            resp.d_term              = d_currentTerm;
            resp.d_sourceNodeId      = d_config.d_selfId;
            resp.d_destinationNodeId = msg.d_sourceNodeId;
            resp.d_success           = false;
            resp.d_matchIndex        = d_log_p->lastIndex();
            resp.d_rejectedIndex     = msg.d_prevLogIndex;
            output->d_messages.push_back(resp);
            return;
        }

        bsls::Types::Uint64 existingTerm = d_log_p->term(msg.d_prevLogIndex);
        if (existingTerm != msg.d_prevLogTerm) {
            BALL_LOG_INFO << "[partition " << d_config.d_partitionId
                          << "] self(" << selfName() << ") [term "
                          << d_currentTerm
                          << "] REJECT AppendEntries (prevLogTerm mismatch) "
                          << "from " << nodeName(msg.d_sourceNodeId)
                          << ", prevLogIndex=" << msg.d_prevLogIndex
                          << ", myTerm=" << existingTerm
                          << " != msgPrevLogTerm=" << msg.d_prevLogTerm
                          << "; truncating from " << msg.d_prevLogIndex;

            // A committed entry is on a quorum and in the log of every later
            // leader, so no leader asks for one to be dropped.
            BSLS_ASSERT_SAFE(msg.d_prevLogIndex > d_commitIndex);

            // Truncate conflicting entries
            const int truncateRc = d_log_p->truncateFrom(msg.d_prevLogIndex);
            if (0 != truncateRc) {
                // The conflicting entries are still here; the rejection below
                // reports what the log actually holds.
                BALL_LOG_ERROR << "[partition " << d_config.d_partitionId
                               << "] self(" << selfName()
                               << ") failed to truncate from "
                               << msg.d_prevLogIndex << ", rc=" << truncateRc;
            }

            RaftMessage resp(d_allocator_p);
            resp.d_type              = RaftMessageType::e_APPEND_ENTRIES_RESP;
            resp.d_term              = d_currentTerm;
            resp.d_sourceNodeId      = d_config.d_selfId;
            resp.d_destinationNodeId = msg.d_sourceNodeId;
            resp.d_success           = false;
            resp.d_matchIndex        = d_log_p->lastIndex();
            resp.d_rejectedIndex     = msg.d_prevLogIndex;
            output->d_messages.push_back(resp);
            return;
        }
    }

    // Append new entries (skip entries already present).  The log's own last
    // index is tracked here rather than asked for once per entry: entries
    // arrive in order, so each append leaves it at that entry's index.
    bsls::Types::Uint64 lastIndex = d_log_p->lastIndex();

    // Raft 5.3: what this node has verified against the leader is
    // 'prevLogIndex' plus the entries accepted below, and that -- not the
    // log's own end -- is both what the commit index may advance to and what
    // the response reports.  Entries held above 'prevLogIndex' that this
    // message did not carry were checked against nothing; an empty
    // AppendEntries carries none, so it verifies only 'prevLogIndex'.
    bsls::Types::Uint64 matchIndex = msg.d_prevLogIndex;

    // Cleared if a truncation or an append below fails, which cuts the batch
    // short.
    bool accepted = true;

    for (bsl::vector<LogEntry>::size_type i = 0; i < msg.d_entries.size();
         ++i) {
        bsls::Types::Uint64 entryIndex = msg.d_prevLogIndex + 1 + i;

        if (entryIndex <= d_log_p->snapshotIndex()) {
            // Compacted, so committed: every leader's log holds the same
            // entry at this index.  This is to avoid reading term 0 for the
            // entry ('term') and truncating a committed entry.
            matchIndex = entryIndex;
            continue;  // CONTINUE
        }

        if (entryIndex <= lastIndex) {
            bsls::Types::Uint64 existingTerm = d_log_p->term(entryIndex);
            if (existingTerm == msg.d_entries[i].d_term) {
                matchIndex = entryIndex;
                continue;
            }

            // As above: no leader asks for a committed entry to be dropped.
            BSLS_ASSERT_SAFE(entryIndex > d_commitIndex);

            const int truncateRc = d_log_p->truncateFrom(entryIndex);
            if (0 != truncateRc) {
                // The conflicting entries are still here, so 'append' would
                // put this one above them rather than at 'entryIndex'.
                BALL_LOG_ERROR
                    << "[partition " << d_config.d_partitionId << "] self("
                    << selfName() << ") failed to truncate from " << entryIndex
                    << ", rc=" << truncateRc << "; truncating this batch";
                accepted = false;
                break;  // BREAK
            }
        }

        int rc = d_log_p->append(msg.d_entries[i].d_term,
                                 msg.d_entries[i].d_data);
        if (rc != 0) {
            // The log refused it, so this node does not have it and must not
            // claim it below.
            BALL_LOG_ERROR << "[partition " << d_config.d_partitionId
                           << "] self(" << selfName()
                           << ") failed to append entry at index "
                           << entryIndex << ", rc=" << rc
                           << "; truncating this batch";
            accepted = false;
            break;  // BREAK
        }
        lastIndex  = entryIndex;
        matchIndex = entryIndex;
    }

    // Advance commit index
    if (msg.d_leaderCommit > d_commitIndex) {
        bsls::Types::Uint64 newCommit = bsl::min(msg.d_leaderCommit,
                                                 matchIndex);
        if (newCommit > d_commitIndex) {
            commitTo(output, newCommit);
        }
    }

    RaftMessage resp(d_allocator_p);
    resp.d_type              = RaftMessageType::e_APPEND_ENTRIES_RESP;
    resp.d_term              = d_currentTerm;
    resp.d_sourceNodeId      = d_config.d_selfId;
    resp.d_destinationNodeId = msg.d_sourceNodeId;
    resp.d_success           = accepted;
    resp.d_matchIndex        = matchIndex;

    if (!accepted) {
        // 'matchIndex' covers only what was taken, and the leader lowers its
        // own figure to it on a rejection but not on a success.
        resp.d_rejectedIndex = msg.d_prevLogIndex;
    }

    output->d_messages.push_back(resp);
}

void RaftNode::handleAppendEntriesResp(RaftNodeOutput*    output,
                                       const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    if (d_state != RaftState::e_LEADER) {
        return;
    }

    // A response carries the term the peer answered in.  A higher one stepped
    // this node down in 'step', so anything left that does not match is from
    // an earlier stint of this node's leadership: its 'matchIndex' describes a
    // log another leader has since truncated, and 'advanceCommitIndex' would
    // count it toward a quorum for entries the peer does not hold.
    if (msg.d_term != d_currentTerm) {
        return;
    }

    bsl::unordered_map<int, PeerState>::iterator it = d_peerStates.find(
        msg.d_sourceNodeId);
    if (it == d_peerStates.end()) {
        return;
    }

    if (msg.d_success) {
        if (msg.d_matchIndex > it->second.d_matchIndex) {
            it->second.d_matchIndex   = msg.d_matchIndex;
            it->second.d_stalledTicks = 0;

            // Only ever move 'nextIndex' forward here: sends advance it
            // optimistically, so a response to an earlier send reports a
            // 'matchIndex' behind what has already gone out.
            if (msg.d_matchIndex + 1 > it->second.d_nextIndex) {
                it->second.d_nextIndex = msg.d_matchIndex + 1;
            }
        }

        // The peer accepted (an optimistic boundary probe, or normal
        // replication): its match index is now known, so replication can
        // pipeline, and it is at/past the snapshot boundary.
        it->second.d_probing       = false;
        it->second.d_probeSent     = false;
        it->second.d_needsSnapshot = false;

        advanceCommitIndex(output);

        // Leadership transfer: if target is caught up, send TimeoutNow
        if (d_transferTargetId == msg.d_sourceNodeId &&
            it->second.d_matchIndex >= d_log_p->lastIndex()) {
            RaftMessage tn(d_allocator_p);
            tn.d_type              = RaftMessageType::e_TIMEOUT_NOW;
            tn.d_term              = d_currentTerm;
            tn.d_sourceNodeId      = d_config.d_selfId;
            tn.d_destinationNodeId = d_transferTargetId;
            output->d_messages.push_back(tn);
            d_transferTargetId = k_INVALID_NODE_ID;
            d_transferTicks    = 0;
        }
    }
    else {
        // A peer whose log conflicts rejects every message the leader has in
        // flight, not just the first.  Only the first truncates it; the rest
        // then have a 'prevLogIndex' past its end and report the same last
        // index, so the backoff below computes the same 'nextIndex' for each.
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") [term " << d_currentTerm
                      << "] LEADER got REJECT from peer "
                      << nodeName(msg.d_sourceNodeId)
                      << " (peerMatchIndex=" << msg.d_matchIndex
                      << ", rejectedIndex=" << msg.d_rejectedIndex
                      << ", nextIndex(before)=" << it->second.d_nextIndex
                      << "); backing off and retrying";

        // Everything optimistically sent past the divergence is void.  Go
        // back to probing so the retry is the only message in flight and its
        // response is unambiguous.
        it->second.d_probing      = true;
        it->second.d_probeSent    = false;
        it->second.d_stalledTicks = 0;

        // If the peer's reported lastIndex is below the snapshot boundary, it
        // genuinely lacks 'snapshotIndex' -- an optimistic boundary probe
        // cannot succeed, so remember to go straight to InstallSnapshot on the
        // retry below (prevents re-probing when the reject leaves 'nextIndex'
        // back at 'snapshotIndex').
        if (msg.d_matchIndex < d_log_p->snapshotIndex()) {
            it->second.d_needsSnapshot = true;
        }

        // A peer can report less than it once acked: files wiped, a crash
        // before the acked records reached disk, a snapshot that replaced its
        // log.  Lower 'd_matchIndex' to the report, or 'advanceCommitIndex'
        // counts this peer toward a quorum for entries it no longer holds.
        if (msg.d_matchIndex < it->second.d_matchIndex) {
            it->second.d_matchIndex = msg.d_matchIndex;
        }

        // Resume from the peer's own last index rather than stepping down one
        // at a time.  A peer whose files were wiped reports 0 and is served
        // its whole log on the next send, and repeating this for a second
        // rejection of the same divergence computes the same 'nextIndex'.
        if (msg.d_matchIndex < it->second.d_nextIndex) {
            it->second.d_nextIndex = msg.d_matchIndex + 1;
        }
        else if (it->second.d_nextIndex > 1) {
            it->second.d_nextIndex--;
        }
    }
}

void RaftNode::handleTimeoutNow(RaftNodeOutput* output, const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);
    (void)msg;

    if (d_state != RaftState::e_FOLLOWER) {
        return;
    }

    if (d_electionMode == ElectionMode::e_NEVER) {
        // This node is excluded from leadership; ignore a TimeoutNow (e.g. a
        // leadership transfer targeting it) rather than campaigning.
        return;
    }

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName()
                  << ") received TimeoutNow, starting immediate election";

    becomeCandidate(output, false);
    // Single-node clusters have no peers to respond; self-elect immediately.
    maybeCompleteElection(output, false);
}

void RaftNode::handleInstallSnapshot(RaftNodeOutput*    output,
                                     const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    if (msg.d_term < d_currentTerm) {
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName()
                      << ") rejecting stale InstallSnapshot from "
                      << nodeName(msg.d_sourceNodeId) << ", term "
                      << msg.d_term << " < " << d_currentTerm;
        return;
    }

    // Report a term advance even when already a follower with the same
    // leader: observers key their per-term state (elector status, and with it
    // the "CSL backlog applied for this term" signal) off this flag, and a
    // term advance invalidates it.  Mirrors 'becomeFollower'.
    if (msg.d_term > d_currentTerm) {
        d_currentTerm                    = msg.d_term;
        d_votedFor                       = k_INVALID_NODE_ID;
        output->d_leaderChanged          = true;
        output->d_persistentStateChanged = true;
    }

    d_state = RaftState::e_FOLLOWER;

    if (d_leaderId != msg.d_sourceNodeId) {
        d_leaderId              = msg.d_sourceNodeId;
        output->d_leaderChanged = true;
    }

    resetElectionTimer();

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") received InstallSnapshot from "
                  << nodeName(msg.d_sourceNodeId)
                  << ", lastIncludedIndex=" << msg.d_lastLogIndex
                  << ", lastIncludedTerm=" << msg.d_lastLogTerm;

    // This node already holds the snapshot's last included entry, so
    // installing it would replace a log that is at or ahead of it (Raft 7).
    // Acknowledge instead: the leader clears its pending state and resumes
    // AppendEntries, which reconciles any divergence above this point through
    // the usual prevLogTerm check.  Both conditions are needed -- the index
    // alone can be held by an entry of a different term.
    if (msg.d_lastLogIndex <= d_log_p->lastIndex() &&
        d_log_p->term(msg.d_lastLogIndex) == msg.d_lastLogTerm) {
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") already holds index "
                      << msg.d_lastLogIndex << " at term " << msg.d_lastLogTerm
                      << " (lastIndex=" << d_log_p->lastIndex()
                      << "); acknowledging without installing";

        RaftMessage resp(d_allocator_p);
        resp.d_type              = RaftMessageType::e_INSTALL_SNAPSHOT_RESP;
        resp.d_term              = d_currentTerm;
        resp.d_sourceNodeId      = d_config.d_selfId;
        resp.d_destinationNodeId = msg.d_sourceNodeId;
        resp.d_lastLogIndex      = msg.d_lastLogIndex;
        output->d_messages.push_back(resp);
        return;  // RETURN
    }

    output->d_hasInstallSnapshot = true;
    output->d_installSnapshot    = msg;
}

void RaftNode::handleInstallSnapshotResp(RaftNodeOutput*    output,
                                         const RaftMessage& msg)
{
    BSLS_ASSERT_SAFE(output);

    if (d_state != RaftState::e_LEADER) {
        return;
    }

    if (msg.d_term != d_currentTerm) {
        return;
    }

    bsl::unordered_map<int, PeerState>::iterator it = d_peerStates.find(
        msg.d_sourceNodeId);
    if (it == d_peerStates.end()) {
        return;
    }

    if (msg.d_lastLogIndex != it->second.d_snapshotPendingIndex) {
        // A response to an earlier snapshot, which a timeout or
        // 'forceSnapshot' replaced with a later one before the response
        // arrived.  This is to avoid advancing 'd_matchIndex' to
        // 'd_snapshotPendingIndex' on a peer that holds only the earlier
        // snapshot.
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") ignoring InstallSnapshot response "
                      << "from " << nodeName(msg.d_sourceNodeId)
                      << " for lastIncludedIndex=" << msg.d_lastLogIndex
                      << ", pending lastIncludedIndex="
                      << it->second.d_snapshotPendingIndex;
        return;
    }

    if (it->second.d_snapshotPending) {
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName()
                      << ") received InstallSnapshot response from "
                      << nodeName(msg.d_sourceNodeId) << ", lastIncludedIndex="
                      << it->second.d_snapshotPendingIndex;

        if (it->second.d_snapshotPendingIndex > it->second.d_matchIndex) {
            it->second.d_matchIndex = it->second.d_snapshotPendingIndex;
            it->second.d_nextIndex  = it->second.d_snapshotPendingIndex + 1;
        }
        it->second.d_snapshotForced = false;
    }

    it->second.d_snapshotPending      = false;
    it->second.d_snapshotPendingTicks = 0;

    advanceCommitIndex(output);
}

void RaftNode::flushSends(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);

    d_appendsSinceFlush = 0;

    if (d_state != RaftState::e_LEADER) {
        d_heartbeatDue = false;
        return;  // RETURN
    }

    // Where this round starts: 'output' may already carry a response or a vote
    // from the event that led here, and only messages built below may be
    // joined by a later peer of this round.
    const bsl::vector<RaftMessage>::size_type roundBegin =
        output->d_messages.size();

    // Growing this vector copies the messages already in it, entries and all.
    output->d_messages.reserve(roundBegin + d_peerStates.size());

    for (bsl::unordered_map<int, PeerState>::iterator it =
             d_peerStates.begin();
         it != d_peerStates.end();
         ++it) {
        sendAppendEntries(output, it->first, &it->second, roundBegin);
    }

    d_heartbeatDue = false;
}

void RaftNode::sendAppendEntries(
    RaftNodeOutput*                     output,
    int                                 peerId,
    PeerState*                          peer,
    bsl::vector<RaftMessage>::size_type roundBegin)
{
    BSLS_ASSERT_SAFE(output);
    BSLS_ASSERT_SAFE(peer);
    BSLS_ASSERT_SAFE(d_state == RaftState::e_LEADER);

    if (!peer->d_isAvailable) {
        return;  // RETURN
    }

    // A snapshot in flight supersedes replication entirely; 'tick()' clears it
    // on timeout.
    if (peer->d_snapshotPending) {
        return;  // RETURN
    }

    if (peer->d_snapshotForced) {
        sendInstallSnapshot(output, peerId, peer);
        return;  // RETURN
    }

    // The peer's log has forked and its rejection is still in flight: one
    // entry-carrying message at a time, so it is not streamed entries it is
    // going to discard.
    if (peer->d_probing && peer->d_probeSent) {
        return;  // RETURN
    }

    const bsls::Types::Uint64 nextIdx       = peer->d_nextIndex;
    const bsls::Types::Uint64 snapshotIndex = d_log_p->snapshotIndex();
    const bsls::Types::Uint64 lastIndex     = d_log_p->lastIndex();

    // Anchor first, so that the join below is one test for both the normal
    // path and the boundary probe.
    bsls::Types::Uint64 prevLogIndex = 0;
    bsls::Types::Uint64 prevLogTerm  = 0;

    if (nextIdx <= snapshotIndex) {
        // 'nextIdx - 1' is at or below the compacted snapshot boundary, so no
        // AppendEntries can be built from the log.  Try one optimistic
        // AppendEntries anchored at the boundary before falling back to
        // 'InstallSnapshot': a peer already at 'snapshotIndex' accepts it, one
        // genuinely behind rejects it and gets the snapshot on retry.
        if (nextIdx != snapshotIndex || peer->d_needsSnapshot) {
            sendInstallSnapshot(output, peerId, peer);
            return;  // RETURN
        }

        prevLogIndex = snapshotIndex;
        prevLogTerm  = d_log_p->snapshotTerm();
    }
    else {
        peer->d_needsSnapshot = false;

        prevLogIndex = nextIdx - 1;
        prevLogTerm  = d_log_p->term(prevLogIndex);
    }

    // A peer not yet told that the compaction at 'snapshotIndex' committed
    // must be told before it is sent anything past it: a replica appends
    // entries before it applies commits, so entries sent now would land in the
    // file set its rollover is about to replace.  Withhold the entries; the
    // commit rides in the empty message, which the peer caps at
    // 'prevLogIndex' -- at or above 'snapshotIndex' on every path reaching
    // here.  Sending it is enough to release the hold, so the next round
    // resumes entries, and they reach the peer after this message on the same
    // ordered channel.
    const bool holdEntries = peer->d_sentCommit < snapshotIndex &&
                             snapshotIndex <= d_commitIndex;

    // Sends are optimistic, so 'nextIndex' runs ahead of what the peer has
    // acked.  Withhold entries once too much is outstanding: a peer that has
    // stopped answering would otherwise be queued the log as fast as it is
    // produced, and the channel buffer neither blocks nor drops.
    // Added, not subtracted: a rejection can leave 'nextIndex' below
    // 'matchIndex', and the difference would wrap to a huge unsigned value
    // that suppresses this peer for good.
    const bool tooManyUnacked = nextIdx > peer->d_matchIndex + 1 +
                                              d_config.d_maxUnackedEntries;

    const bool sendEntries = prevLogIndex < lastIndex && !holdEntries &&
                             !tooManyUnacked;

    if (!sendEntries) {
        // Why an empty message is still worth sending: it carries
        // 'prevLogIndex' and 'leaderCommit', and its response is what corrects
        // 'matchIndex' and 'nextIndex'.  Without it a peer whose 'matchIndex'
        // is still the 'reset' value of 0 -- every peer after 'becomeLeader'
        // or a reconnect -- would have nothing to answer, so nothing would
        // ever correct it.
        if (!holdEntries && !d_heartbeatDue &&
            !(d_config.d_broadcastHeartbeatOnCommit &&
              peer->d_sentCommit < d_commitIndex)) {
            return;  // RETURN
        }
    }

    // A peer at the same anchor carrying the same entries is owed the same
    // bytes, so join that message rather than build a second one saying the
    // same thing.  A held peer must not join one carrying entries, nor a
    // peer owed entries join a held peer's empty one.
    RaftMessage* msg_p = 0;
    for (bsl::vector<RaftMessage>::size_type i = roundBegin;
         i < output->d_messages.size();
         ++i) {
        RaftMessage& m = output->d_messages[i];
        if (m.d_type == RaftMessageType::e_APPEND_ENTRIES &&
            m.d_prevLogIndex == prevLogIndex &&
            m.d_entries.empty() != sendEntries) {
            m.addDestination(peerId);
            msg_p = &m;
            break;
        }
    }

    if (!msg_p) {
        // Built in place: 'RaftMessage' holds the entries by value, so filling
        // a local and pushing it would copy every one of them.
        output->d_messages.emplace_back();
        msg_p = &output->d_messages.back();

        msg_p->d_type              = RaftMessageType::e_APPEND_ENTRIES;
        msg_p->d_term              = d_currentTerm;
        msg_p->d_sourceNodeId      = d_config.d_selfId;
        msg_p->d_destinationNodeId = peerId;
        msg_p->d_prevLogIndex      = prevLogIndex;
        msg_p->d_prevLogTerm       = prevLogTerm;

        // This node's whole commit index.  The receiver caps its own commit
        // index at what it has verified ('handleAppendEntries').
        msg_p->d_leaderCommit = d_commitIndex;

        if (sendEntries) {
            d_log_p->entries(prevLogIndex + 1,
                             lastIndex + 1,
                             &msg_p->d_entries,
                             k_MAX_ENTRIES_PER_MESSAGE,
                             k_MAX_ENTRY_BYTES_PER_MESSAGE);
        }
    }

    peer->d_sentCommit = msg_p->d_leaderCommit;

    // An empty (heartbeat) message moves nothing, so it neither draws the
    // probe guard nor advances 'nextIndex'.
    if (!msg_p->d_entries.empty()) {
        peer->d_probeSent = peer->d_probing;

        // Advance past what was just sent, so the next round builds the next
        // non-overlapping message instead of resending these entries.  A
        // rejection recomputes 'nextIndex' from the peer's own 'matchIndex'.
        peer->d_nextIndex = prevLogIndex + msg_p->d_entries.size() + 1;
    }
}

void RaftNode::sendInstallSnapshot(RaftNodeOutput* output,
                                   int             peerId,
                                   PeerState*      peer)
{
    BSLS_ASSERT_SAFE(output);
    BSLS_ASSERT_SAFE(peer);

    RaftMessage snap(d_allocator_p);
    snap.d_type              = RaftMessageType::e_INSTALL_SNAPSHOT;
    snap.d_term              = d_currentTerm;
    snap.d_sourceNodeId      = d_config.d_selfId;
    snap.d_destinationNodeId = peerId;
    snap.d_lastLogIndex      = d_log_p->snapshotIndex();
    snap.d_lastLogTerm       = d_log_p->snapshotTerm();
    output->d_messages.push_back(snap);

    peer->d_snapshotPending      = true;
    peer->d_snapshotPendingTicks = 0;
    peer->d_snapshotPendingIndex = snap.d_lastLogIndex;
    peer->d_snapshotPendingTerm  = snap.d_lastLogTerm;
    peer->d_needsSnapshot        = false;
}

void RaftNode::commitTo(RaftNodeOutput* output, bsls::Types::Uint64 newCommit)
{
    BSLS_ASSERT_SAFE(output);
    BSLS_ASSERT_SAFE(newCommit > d_commitIndex);
    BSLS_ASSERT_SAFE(newCommit <= d_log_p->lastIndex());

    d_commitIndex = newCommit;

    loadCommittedBatch(output);
}

void RaftNode::loadCommittedBatch(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);

    if (d_lastAppliedCommit >= d_commitIndex) {
        return;  // RETURN
    }

    const bsls::Types::Uint64 cap     = k_MAX_APPLY_PER_BATCH;
    const bsls::Types::Uint64 pending = d_commitIndex - d_lastAppliedCommit;
    const bsls::Types::Uint64 count   = bsl::min(pending, cap);

    const bsl::vector<LogEntry>::size_type before = output->d_committed.size();
    output->d_committed.reserve(before + count);

    d_log_p->entries(d_lastAppliedCommit + 1,
                     d_lastAppliedCommit + 1 + count,
                     &output->d_committed,
                     count,  // maxCount
                     0);     // maxBytes

    // An unreadable entry cuts the range short; the ones past it stay
    // unapplied and are retried on the next pass.
    d_lastAppliedCommit += output->d_committed.size() - before;

    if (d_lastAppliedCommit < d_commitIndex) {
        output->d_hasMoreToApply = true;
    }
}

void RaftNode::advanceCommitIndex(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);
    BSLS_ASSERT_SAFE(d_state == RaftState::e_LEADER);

    // Find the highest N such that a majority of matchIndex[i] >= N
    // and log[N].term == currentTerm.
    d_matchIndices.clear();
    d_matchIndices.push_back(d_log_p->lastIndex());  // leader's own match

    for (bsl::unordered_map<int, PeerState>::const_iterator it =
             d_peerStates.begin();
         it != d_peerStates.end();
         ++it) {
        d_matchIndices.push_back(it->second.d_matchIndex);
    }

    bsl::sort(d_matchIndices.begin(), d_matchIndices.end());

    // The median (index at quorum-1 from the end) is the highest N
    // replicated on a majority.
    unsigned int        quorumIdx = d_matchIndices.size() - quorum();
    bsls::Types::Uint64 newCommit = d_matchIndices[quorumIdx];

    if (newCommit > d_commitIndex) {
        const bsls::Types::Uint64 commitTerm = d_log_p->term(newCommit);

        // Raft §5.4.2: a leader only commits an entry from its own term.
        if (commitTerm == d_currentTerm) {
            commitTo(output, newCommit);

            // The peers this advance leaves behind learn the new commit index
            // from the next round, which the caller runs as soon as it is done
            // with the event that led here.  A replica may not deliver a PUSH
            // until it has applied the entry carrying its payload, so this
            // must not wait for the next heartbeat.
        }
    }
}

// PRIVATE ACCESSORS
const char* RaftNode::nodeName(int id) const
{
    if (k_INVALID_NODE_ID == id) {
        // Where a log prints a node that is absent: no leader, no vote cast.
        return "none";  // RETURN
    }

    if (d_config.d_selfId == id) {
        return d_config.d_nodeName.c_str();  // RETURN
    }

    bsl::unordered_map<int, PeerState>::const_iterator it = d_peerStates.find(
        id);

    // Every member of the group has a 'PeerState', carrying its name, from
    // construction on.
    BSLS_ASSERT_SAFE(it != d_peerStates.end());

    return it->second.d_name.c_str();
}

const char* RaftNode::selfName() const
{
    return d_config.d_nodeName.c_str();
}

// MANIPULATORS
RaftNodeOutput* RaftNode::currentOutput()
{
    return d_output.d_isDispatching ? d_output.addNested() : &d_output;
}

void RaftNode::tick()
{
    tick(currentOutput());
}

void RaftNode::step(const RaftMessage& message)
{
    step(currentOutput(), message);
}

void RaftNode::loadCommittedBatch()
{
    loadCommittedBatch(currentOutput());
}

void RaftNode::flushSends()
{
    flushSends(currentOutput());
}

int RaftNode::propose(const bsl::shared_ptr<bdlbb::Blob>& data)
{
    return propose(currentOutput(), data);
}

int RaftNode::transferLeadership(int targetNodeId)
{
    return transferLeadership(currentOutput(), targetNodeId);
}

void RaftNode::setElectionMode(ElectionMode::Enum mode)
{
    setElectionMode(currentOutput(), mode);
}

void RaftNode::forceSnapshot()
{
    forceSnapshot(currentOutput());
}

void RaftNode::tick(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);

    if (d_state == RaftState::e_LEADER) {
        // Clear the in-flight guard of any peer whose response never arrived,
        // so it becomes sendable again.
        for (bsl::unordered_map<int, PeerState>::iterator it =
                 d_peerStates.begin();
             it != d_peerStates.end();
             ++it) {
            if (it->second.d_snapshotPending) {
                if (++it->second.d_snapshotPendingTicks >=
                    d_config.d_snapshotTimeoutTicks) {
                    BALL_LOG_INFO
                        << "[partition " << d_config.d_partitionId << "] self("
                        << selfName()
                        << ") timed out waiting for InstallSnapshotResp "
                        << "from " << it->second.d_name << "; retrying";
                    it->second.d_snapshotPending      = false;
                    it->second.d_snapshotPendingTicks = 0;
                }
            }

            // The response to a probe never arrived, so the guard at the top
            // of 'sendAppendEntries' would suppress this peer for good.  Clear
            // it and let the next round send again.
            //
            // 'nextIndex' is left where it is.  A message at a position the
            // peer does not hold draws a rejection carrying the peer's own
            // position, and that is what corrects it (Raft 5.3: 'nextIndex'
            // decreases on rejection, and on nothing else).  Rewinding here
            // instead put 'nextIndex' at 'matchIndex + 1', which is 1 whenever
            // 'matchIndex' is still the 'reset' value -- below 'snapshotIndex'
            // on a compacted log, so a caught-up peer was sent a full
            // snapshot.
            if (it->second.d_probeSent) {
                if (++it->second.d_stalledTicks >=
                    d_config.d_electionTimeoutMin) {
                    BALL_LOG_INFO
                        << "[partition " << d_config.d_partitionId << "] self("
                        << selfName()
                        << ") timed out waiting for AppendEntriesResp from "
                        << it->second.d_name << "; retrying";
                    it->second.d_probeSent    = false;
                    it->second.d_stalledTicks = 0;
                }
            }
        }

        if (k_INVALID_NODE_ID != d_transferTargetId) {
            // The target is still behind.  Under load it may stay behind for
            // as long as this node keeps appending, and the arming is what
            // holds this partition's proposals, so it cannot wait
            // indefinitely (Raft dissertation 3.10: abandon after about an
            // election timeout and resume normal operation).  The caller
            // polls for the new primary and retries.
            if (++d_transferTicks >= d_config.d_electionTimeoutMin) {
                BALL_LOG_WARN
                    << "[partition " << d_config.d_partitionId << "] self("
                    << selfName() << ") abandoning leadership transfer to "
                    << nodeName(d_transferTargetId)
                    << ": it did not catch up within an election timeout.";
                d_transferTargetId = k_INVALID_NODE_ID;
                d_transferTicks    = 0;
            }
        }

        d_heartbeatTicks++;
        if (d_heartbeatTicks >= d_config.d_heartbeatInterval) {
            d_heartbeatTicks = 0;
            d_heartbeatDue   = true;
        }
    }
    else {
        d_electionTicks++;
        if (d_electionTicks >= d_electionTimeout) {
            if (d_electionMode == ElectionMode::e_NEVER) {
                // Excluded from leadership: never campaign.  Also drop any
                // sticky leader now that it has stopped heartbeating (this
                // timeout fired), so this node grants pre-votes to an eligible
                // candidate instead of denying them in 'handleRequestVote' --
                // otherwise a forced takeover ('e_FORCE' elsewhere) would
                // stall on the excluded nodes' sticky-leader denial.  It still
                // does not become a candidate itself.
                d_leaderId = k_INVALID_NODE_ID;
                // Publish the loss, else the cluster state keeps reporting the
                // silent leader as active.
                output->d_leaderChanged = true;
                resetElectionTimer();
                return;  // RETURN
            }
            // 'e_NORMAL' and 'e_FORCE' both campaign with pre-vote.  Pre-vote
            // is what prevents term inflation when a quorum is unreachable
            // (e.g. the other partition members are down or suspended):
            // without it, a forced node would bump the term every timeout and
            // never win, and on a suspended peer's resume that inflated term
            // causes churn. The excluded voters above drop their sticky leader
            // on timeout, so they still grant this pre-vote once the old
            // leader is gone.
            const bool preVote = d_config.d_preVote;
            becomeCandidate(output, preVote);
            // A single-node cluster has no peers to respond, so complete the
            // election immediately from the self vote.
            maybeCompleteElection(output, preVote);
        }
    }
}

void RaftNode::step(RaftNodeOutput* output, const RaftMessage& message)
{
    BSLS_ASSERT_SAFE(output);

    // All messages: if term > currentTerm, step down
    if (!message.d_preVote && message.d_term > d_currentTerm) {
        if (message.d_type == RaftMessageType::e_REQUEST_VOTE) {
            // Will be handled in handleRequestVote
        }
        else if (message.d_type == RaftMessageType::e_APPEND_ENTRIES) {
            // Will be handled in handleAppendEntries
        }
        else {
            becomeFollower(output, message.d_term, k_INVALID_NODE_ID);
        }
    }

    switch (message.d_type) {
    case RaftMessageType::e_REQUEST_VOTE: {
        handleRequestVote(output, message);
    } break;
    case RaftMessageType::e_REQUEST_VOTE_RESP: {
        handleRequestVoteResp(output, message);
    } break;
    case RaftMessageType::e_APPEND_ENTRIES: {
        handleAppendEntries(output, message);
    } break;
    case RaftMessageType::e_APPEND_ENTRIES_RESP: {
        handleAppendEntriesResp(output, message);
    } break;
    case RaftMessageType::e_TIMEOUT_NOW: {
        handleTimeoutNow(output, message);
    } break;
    case RaftMessageType::e_INSTALL_SNAPSHOT: {
        handleInstallSnapshot(output, message);
    } break;
    case RaftMessageType::e_INSTALL_SNAPSHOT_RESP: {
        handleInstallSnapshotResp(output, message);
    } break;
    default: {
        BALL_LOG_WARN << "[partition " << d_config.d_partitionId << "] self("
                      << selfName()
                      << ") received unknown message type: " << message.d_type;
    } break;
    }
}

int RaftNode::propose(RaftNodeOutput*                     output,
                      const bsl::shared_ptr<bdlbb::Blob>& data)
{
    BSLS_ASSERT_SAFE(output);

    if (d_state != RaftState::e_LEADER) {
        BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") [term " << d_currentTerm
                      << "] PROPOSE rejected: not leader (state=" << d_state
                      << ")";
        return -1;
    }

    int rc = d_log_p->append(d_currentTerm, data);
    if (rc != 0) {
        // The log refused the entry (e.g. 'format*Record' failed because the
        // active file set is out of space or unavailable).  Do NOT proceed to
        // replicate/commit a non-existent entry -- surface the failure so the
        // caller can react instead of silently stalling (an unappended entry
        // never commits, so any state keyed on it would deadlock).
        BALL_LOG_ERROR << "[partition " << d_config.d_partitionId << "] self("
                       << selfName() << ") [term " << d_currentTerm
                       << "] PROPOSE FAILED to append to log, rc=" << rc
                       << " (lastIndex=" << d_log_p->lastIndex() << ")";
        return rc;  // RETURN
    }

    // A lone node is its own quorum, so the entry just appended is committed
    // here.  With peers there is nothing to compute: the leader's index is the
    // largest in the match set and the quorum order statistic never sits at
    // the largest, so an append alone cannot move the commit index.
    if (d_peerStates.empty()) {
        commitTo(output, d_log_p->lastIndex());
    }

    // Peers are served by the round the caller runs once it is done with the
    // batch this proposal belongs to -- unless enough has piled up that
    // waiting would hold entries back too long.  The caller's flush is not
    // bounded in time: a dispatcher batch runs until its queue drains.
    if (++d_appendsSinceFlush >= k_SEND_TRIGGER_ENTRIES) {
        flushSends(output);
    }

    return 0;
}

void RaftNode::forceSnapshot(RaftNodeOutput* output)
{
    BSLS_ASSERT_SAFE(output);
    BSLS_ASSERT_SAFE(d_state == RaftState::e_LEADER);

    const bsls::Types::Uint64 snapshotIndex = d_log_p->snapshotIndex();

    setCommitIndex(snapshotIndex);

    for (bsl::unordered_map<int, PeerState>::iterator it =
             d_peerStates.begin();
         it != d_peerStates.end();
         ++it) {
        it->second.reset(snapshotIndex + 1);
        it->second.d_snapshotForced = true;
    }

    d_heartbeatDue = true;

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") [term " << d_currentTerm
                  << "] sending every peer the snapshot at index "
                  << snapshotIndex + 1;

    // A lone node is its own quorum.
    if (d_peerStates.empty()) {
        commitTo(output, d_log_p->lastIndex());
    }
}

void RaftNode::setCommitIndex(bsls::Types::Uint64 index)
{
    d_commitIndex       = index;
    d_lastAppliedCommit = index;
}

void RaftNode::initRecoveredState(bsls::Types::Uint64 term,
                                  bsls::Types::Uint64 commitIndex)
{
    if (term > d_currentTerm) {
        d_currentTerm = term;
    }
    if (commitIndex > d_commitIndex) {
        d_commitIndex = commitIndex;
    }
    if (commitIndex > d_lastAppliedCommit) {
        d_lastAppliedCommit = commitIndex;
    }
}

void RaftNode::restorePersistentState(const PersistentState& state)
{
    if (state.d_currentTerm > d_currentTerm) {
        d_currentTerm = state.d_currentTerm;
    }

    // A vote from an older term does not count in this one.
    d_votedFor = state.d_voteTerm == d_currentTerm ? state.d_votedFor
                                                   : k_INVALID_NODE_ID;

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") restored " << state << ": term "
                  << d_currentTerm << ", votedFor=" << nodeName(d_votedFor);
}

PersistentState RaftNode::persistentState() const
{
    PersistentState state;
    state.d_currentTerm = d_currentTerm;
    if (d_votedFor != k_INVALID_NODE_ID) {
        state.d_voteTerm = d_currentTerm;
        state.d_votedFor = d_votedFor;
    }
    return state;
}

void RaftNode::setPeerAvailability(int peerNodeId, bool isAvailable)
{
    bsl::unordered_map<int, PeerState>::iterator it = d_peerStates.find(
        peerNodeId);
    if (it == d_peerStates.end()) {
        return;  // RETURN
    }

    if (it->second.d_isAvailable == isAvailable) {
        return;  // RETURN
    }

    it->second.d_isAvailable = isAvailable;

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") peer " << it->second.d_name << " is now "
                  << (isAvailable ? "reachable" : "unreachable");

    // Either direction invalidates what this leader believed about the peer:
    // nothing survives the channel, and on the way back it may have restarted.
    // In particular a snapshot left marked in flight would suppress
    // replication to it until that times out.
    it->second.reset(d_log_p->lastIndex() + 1);
}

int RaftNode::transferLeadership(RaftNodeOutput* output, int targetNodeId)
{
    BSLS_ASSERT_SAFE(output);

    enum {
        rc_SUCCESS              = 0,
        rc_NOT_LEADER           = -1,
        rc_UNKNOWN_TARGET       = -2,
        rc_TRANSFER_IN_PROGRESS = -3
    };

    if (d_state != RaftState::e_LEADER) {
        return rc_NOT_LEADER;  // RETURN
    }

    if (d_peerStates.find(targetNodeId) == d_peerStates.end()) {
        return rc_UNKNOWN_TARGET;  // RETURN
    }

    if (k_INVALID_NODE_ID != d_transferTargetId) {
        // Rejected rather than re-armed.  Re-arming restarts the clock that
        // gives the transfer up, so a caller retrying one that is not
        // converging would keep it alive for as long as it retries -- and
        // with it the hold 'PartitionRaft::propose' puts on this partition's
        // writes.
        BALL_LOG_WARN << "[partition " << d_config.d_partitionId << "] self("
                      << selfName() << ") rejecting leadership transfer to "
                      << nodeName(targetNodeId) << ": a transfer to "
                      << nodeName(d_transferTargetId)
                      << " is already under way.";
        return rc_TRANSFER_IN_PROGRESS;  // RETURN
    }

    d_transferTargetId = targetNodeId;
    d_transferTicks    = 0;

    PeerState& ps = d_peerStates[targetNodeId];
    if (ps.d_matchIndex >= d_log_p->lastIndex()) {
        RaftMessage tn(d_allocator_p);
        tn.d_type              = RaftMessageType::e_TIMEOUT_NOW;
        tn.d_term              = d_currentTerm;
        tn.d_sourceNodeId      = d_config.d_selfId;
        tn.d_destinationNodeId = targetNodeId;
        output->d_messages.push_back(tn);
        d_transferTargetId = k_INVALID_NODE_ID;
    }
    else {
        // Catch the target up first; the round that does so runs when the
        // caller flushes, and 'handleAppendEntriesResp' sends the TimeoutNow
        // once the target reports it is current.  'tick' abandons the
        // transfer if that never happens.
        flushSends(output);
    }

    return rc_SUCCESS;
}

void RaftNode::setElectionMode(RaftNodeOutput* output, ElectionMode::Enum mode)
{
    BSLS_ASSERT_SAFE(output);

    if (d_electionMode == mode) {
        return;  // RETURN
    }

    BALL_LOG_INFO << "[partition " << d_config.d_partitionId << "] self("
                  << selfName() << ") [term " << d_currentTerm
                  << "] election mode " << d_electionMode << " -> " << mode;

    d_electionMode = mode;

    if (mode == ElectionMode::e_FORCE) {
        // Force this node to become leader, but do NOT disrupt a healthy
        // existing leader: campaign immediately only when the seat is open
        // (leaderless).  If another node is currently leading, defer --
        // 'tick()' campaigns once that leader stops heartbeating (election
        // timeout), which is the only situation a takeover is wanted (the
        // prior leader died, or was set 'e_NEVER' and stepped down).  This
        // keeps 'set_quorum(1)' on the CSL leader (see
        // 'ClusterOrchestrator::processCommand') from stealing a partition
        // primary held by another node -- the CSL leader and a partition's
        // primary are frequently different nodes.
        //
        // Campaign with pre-vote (not a bare real election): pre-vote avoids
        // term inflation if a quorum is momentarily unreachable, and 'e_NEVER'
        // voters drop their sticky leader on timeout so they grant it.  The
        // real-vote path still enforces 'isLogUpToDate' (Raft safety).
        if (d_state != RaftState::e_LEADER &&
            d_leaderId == k_INVALID_NODE_ID) {
            const bool preVote = d_config.d_preVote;
            becomeCandidate(output, preVote);
            maybeCompleteElection(output, preVote);
        }
    }
    // 'e_NEVER' applies to future elections only (see 'tick' and
    // 'handleTimeoutNow'); an incumbent leader keeps leading.
}

}  // close package namespace
}  // close enterprise namespace
