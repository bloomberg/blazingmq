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

#ifndef INCLUDED_MQBC_CLUSTERNODESESSION
#define INCLUDED_MQBC_CLUSTERNODESESSION

/// @file mqbc_clusternodesession.h
///
/// @brief Provide a session for interaction with BlazingMQ cluster node.
///
/// @todo Document this component.

// MQB
#include <mqbevt_ackevent.h>
#include <mqbevt_pushevent.h>
#include <mqbi_cluster.h>
#include <mqbi_dispatcher.h>
#include <mqbi_queue.h>
#include <mqbnet_cluster.h>
#include <mqbstat_queuestats.h>

// BMQ
#include <bmqp_ctrlmsg_messages.h>
#include <bmqp_queueid.h>
#include <bmqp_queueinfo.h>
#include <bmqu_atomicgate.h>

// BDE
#include <ball_log.h>
#include <bdlbb_blob.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bsl_unordered_map.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_assert.h>

namespace BloombergLP {
namespace mqbc {

// ========================
// class ClusterNodeSession
// ========================

/// Provide a session for interaction with BlazingMQ cluster node.
class ClusterNodeSession : public mqbi::DispatcherClient,
                           public mqbi::QueueHandleRequester,
                           public mqbi::InlineClient {
  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBC.CLUSTERNODESESSION");

  public:
    // TYPES

    /// Struct holding information associated to a subStream of a queue
    /// opened in this session.
    struct SubQueueInfo {
        /// Stats of this SubQueue, with regards to the client.
        bsl::shared_ptr<mqbstat::QueueStatsClient> d_clientStats_sp;

        // CREATORS

        /// Constructor of a new object, initializes all data members to
        /// default values.
        SubQueueInfo();

        // ACCESSORS
        void onEvent(mqbstat::QueueStatsClient::EventType::Enum type,
                     bsls::Types::Int64                         value) const;
    };

    /// Struct holding the state associated to a queue opened in by the
    /// cluster node.  TBD: this type also exists in `mqba::ClientSession`.
    /// It should be moved to a new component.
    struct QueueState {
        typedef bmqp::QueueInfo<SubQueueInfo> StreamsMap;

        // PUBLIC DATA

        /// QueueHandle of this queue.
        mqbi::QueueHandle* d_handle_p;

        /// Flag to indicate if the final `closeQueue` request for this handle
        /// has been received.  This flag can be used to reject PUT & CONFIRM
        /// messages which some clients try to post after closing a queue
        /// (under certain conditions, such incorrect usage cannot be caught in
        /// the SDK eg, if messages are being posted from one app thread, while
        /// `closeQueue` request is being sent from another app thread).  This
        /// flag can also be used by the queue or queue engine for sanity
        /// checking.
        bool d_isFinalCloseQueueReceived;

        /// Map of subQueueId to information associated to a substream of a
        /// queue opened in this session.
        StreamsMap d_subQueueInfosMap;

        // TRAITS
        BSLMF_NESTED_TRAIT_DECLARATION(QueueState, bslma::UsesBslmaAllocator)

        // CREATORS

        /// Constructor of a new object, initializes all data members to
        /// default values and uses the specified `allocator` for any memory
        /// allocation.
        QueueState(bslma::Allocator* basicAllocator = 0);

        /// Constructor of a new object from the specified `original` and
        /// uses the specified `allocator` for any memory allocation.
        QueueState(const QueueState& original,
                   bslma::Allocator* basicAllocator = 0);
    };

    /// Map of queueId to QueueState
    typedef bsl::unordered_map<int, QueueState> QueueHandleMap;

    typedef QueueHandleMap::iterator QueueHandleMapIter;

    typedef QueueHandleMap::const_iterator QueueHandleMapConstIter;

    typedef QueueState::StreamsMap StreamsMap;

  private:
    // DATA

    /// The corresponding cluster (held as dispatcher client).
    mqbi::DispatcherClient* d_cluster_p;

    /// The corresponding cluster node.
    mqbnet::ClusterNode* d_clusterNode_p;

    /// Context used to uniquely identify this client when requesting a queue
    /// handle.
    /// Changes every time the channel with the peer is reset.  `requesterId`
    /// discriminates against old instance of the peer.  Note that unlike
    /// @bbref{mqba::ClientSession}, an instance of `ClusterNodeSession` is not
    /// destroyed every time channel b/w self node and peer goes down, and thus
    /// self node may contain state associated with peer's old instance.  Also
    /// note that there is no invalid value for this ID, and its value alone
    /// cannot be used to determine if the channel with the peer is up or not.

    bsl::shared_ptr<mqbi::QueueHandleRequesterContext>
        d_queueHandleRequesterContext_sp;

    /// Node status.
    bmqp_ctrlmsg::NodeStatus::Value d_nodeStatus;

    // Extra reference to the stat context
    bsl::shared_ptr<bmqst::StatContext> d_statContext_sp;
    /// PartitionIds for which this node is the primary.
    bsl::vector<int> d_primaryPartitions;

    /// List of queue handles opened on this node by `d_clusterNode_p`.
    QueueHandleMap d_queueHandles;

    /// Gates controlling sending messages inline (from multiple threads).
    bmqu::GateKeeper d_gatePush;
    bmqu::GateKeeper d_gateAck;
    bmqu::GateKeeper d_gatePut;
    bmqu::GateKeeper d_gateConfirm;

    /// Allocator to use.
    bslma::Allocator* d_allocator_p;

  private:
    // NOT IMPLEMENTED
    ClusterNodeSession(const ClusterNodeSession&);             // = delete;
    ClusterNodeSession& operator=(const ClusterNodeSession&);  // = delete;

    void createQueueHandleRequesterContextImpl(
        const bmqp_ctrlmsg::ClientIdentity&        identity,
        const bsl::shared_ptr<bmqst::StatContext>& statContext);

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(ClusterNodeSession,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// @brief Create a new session for the `netNode` of the `cluster`.
    ///
    /// @param cluster The cluster this session belongs to.
    /// @param netNode The cluster node of this session.
    /// @param clusterName The name of the cluster, used in logs.
    /// @param identity The identity of the peer.
    /// @param statContext The stat context of this session.
    /// @param allocator The allocator to use.
    explicit ClusterNodeSession(
        mqbi::DispatcherClient*                    cluster,
        mqbnet::ClusterNode*                       netNode,
        bsl::string_view                           clusterName,
        const bmqp_ctrlmsg::ClientIdentity&        identity,
        const bsl::shared_ptr<bmqst::StatContext>& statContext,
        bslma::Allocator*                          allocator);

    /// Destructor.
    ~ClusterNodeSession() BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS

    /// Teardown this object, i.e., release all resources it has acquired,
    /// such as queue handles.  This method will block until all resources
    /// have been released.
    void teardown();

    void onDispatcherEvent(const mqbi::DispatcherEvent& event)
        BSLS_KEYWORD_OVERRIDE;
    // Called by the 'Dispatcher' when it has the specified 'event' to
    // deliver to the client.

    /// Called by the dispatcher to flush any pending operation. Mainly used
    /// to provide batch and nagling mechanism.  Note that this method will
    /// never be invoked for this type.
    void flush() BSLS_KEYWORD_OVERRIDE;

    /// Return a pointer to the dispatcher this client is associated with.
    mqbi::Dispatcher* dispatcher() BSLS_KEYWORD_OVERRIDE;

    /// Return a reference to the dispatcherClientData.
    mqbi::DispatcherClientData& dispatcherClientData() BSLS_KEYWORD_OVERRIDE;

    /// @brief Update the status of this node session.
    /// @param other Node status of the node this session is connected to.
    /// @param self Node status of the node this session belongs to.
    void setNodeStatus(bmqp_ctrlmsg::NodeStatus::Value other,
                       bmqp_ctrlmsg::NodeStatus::Value self);

    /// Return a reference to the modifiable list of queue handles.
    QueueHandleMap& queueHandles();

    /// Add the specified `partitionId` to the list of partitions for which
    /// this node is the primary.  Behavior is undefined if this partition
    /// is already in the list.
    void addPartitionRaw(int partitionId);

    /// Add the specified `partitionId` to the list of partitions for which
    /// this node is the primary, if its not in the list, and return true.
    /// Return false if `partitionId` is already in the list.
    bool addPartitionSafe(int partitionId);

    /// Remove the specified `partitionId` from the list of partitions for
    /// which this node is the primary, if its in the list, and return true.
    /// Return false if `partitionId` is not in the list.
    bool removePartitionSafe(int partitionId);

    /// Remove all partitions from the list of partitions for which this
    /// node is the primary.
    void removeAllPartitions();

    //   (virtual: mqbi::InlineClient)

    /// @brief Deliver a message to the specified streams of the queue.
    ///
    /// @param msgGUID The GUID of the message.
    /// @param queueId The id of the queue.
    /// @param message The message to deliver; may be empty.
    /// @param attributes The attributes of the message.
    /// @param mps The message properties info of the message.
    /// @param subQueueInfos The streams of the queue to deliver to.
    /// @param isOutOfOrder Whether the message is delivered out of order.
    ///
    /// @return The result of the operation.
    ///
    /// THREAD: This method is called from the Queue's dispatcher thread.
    mqbi::InlineResult::Enum
    sendPush(const bmqt::MessageGUID&                  msgGUID,
             int                                       queueId,
             const bsl::shared_ptr<const bdlbb::Blob>& message,
             const mqbi::StorageMessageAttributes&     attributes,
             const bmqp::MessagePropertiesInfo&        mps,
             const bmqp::Protocol::SubQueueInfosArray& subQueueInfos,
             bool isOutOfOrder) BSLS_KEYWORD_OVERRIDE;

    mqbi::InlineResult::Enum
    sendAck(int                     queueId,
            const bmqp::AckMessage& ackMessage) BSLS_KEYWORD_OVERRIDE;
    // Called by the 'queueId' to send the specified 'ackMessage'.
    //
    // THREAD: This method is called from the Queue's dispatcher thread.

    bmqu::GateKeeper& gatePut();
    bmqu::GateKeeper& gateConfirm();

    /// Create new instance of `QueueHandleRequesterContext` with the same
    /// `identity` and `statContext` but a unique `requesterId`.
    void createQueueHandleRequesterContext();

    // ACCESSORS

    /// Return a pointer to the dispatcher this client is associated with.
    const mqbi::Dispatcher* dispatcher() const BSLS_KEYWORD_OVERRIDE;

    /// Return a reference to the dispatcherClientData.
    const mqbi::DispatcherClientData&
    dispatcherClientData() const BSLS_KEYWORD_OVERRIDE;

    /// Return a printable description of the client (e.g. for logging).
    bsl::string_view description() const BSLS_KEYWORD_OVERRIDE;

    /// Return the associated cluster as the dispatcher client.
    mqbi::DispatcherClient* cluster() const;

    /// Return the associated cluster node.
    mqbnet::ClusterNode* clusterNode() const;

    /// Return the node status.
    bmqp_ctrlmsg::NodeStatus::Value nodeStatus() const;

    /// Return the associated stat context.
    const bsl::shared_ptr<bmqst::StatContext>& statContext() const;

    /// Return a reference to the non-modifiable list of partitions for
    /// which this cluster node is the primary.
    const bsl::vector<int>& primaryPartitions() const;

    /// Return a reference to the non-modifiable list of queue handles.
    const QueueHandleMap& queueHandles() const;

    /// Return true if this node is primary for the specified `partitionId`,
    /// false otherwise.
    bool isPrimaryForPartition(int partitionId) const;

    // ACCESSORS
    //   (virtual: mqbi::QueueHandleRequester)

    /// Return a non-modifiable reference to the context of this requester
    /// of a QueueHandle.
    const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>&
    handleRequesterContext() const BSLS_KEYWORD_OVERRIDE;
};

// ============================================================================
//                            INLINE DEFINITIONS
// ============================================================================

// ---------------------------------------
// struct ClientSessionState::SubQueueInfo
// ---------------------------------------

inline ClusterNodeSession::SubQueueInfo::SubQueueInfo()
: d_clientStats_sp()
{
}

// ACCESSORS
inline void ClusterNodeSession::SubQueueInfo::onEvent(
    mqbstat::QueueStatsClient::EventType::Enum type,
    bsls::Types::Int64                         value) const
{
    if (d_clientStats_sp) {
        d_clientStats_sp->onEvent(type, value);
    }
}

// ------------------------------------
// struct ClusterNodeSession:QueueState
// ------------------------------------

// CREATORS
inline ClusterNodeSession::QueueState::QueueState(
    bslma::Allocator* basicAllocator)
: d_handle_p(0)
, d_isFinalCloseQueueReceived(false)
, d_subQueueInfosMap(basicAllocator)
{
    // NOTHING
}

inline ClusterNodeSession::QueueState::QueueState(
    const QueueState& original,
    bslma::Allocator* basicAllocator)
: d_handle_p(original.d_handle_p)
, d_isFinalCloseQueueReceived(false)
, d_subQueueInfosMap(original.d_subQueueInfosMap, basicAllocator)
{
    // NOTHING
}

// ------------------------
// class ClusterNodeSession
// ------------------------

// MANIPULATORS
inline mqbi::DispatcherClientData& ClusterNodeSession::dispatcherClientData()
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_clusterNode_p);

    return d_cluster_p->dispatcherClientData();
}

inline void
ClusterNodeSession::setNodeStatus(bmqp_ctrlmsg::NodeStatus::Value other,
                                  bmqp_ctrlmsg::NodeStatus::Value self)
{
    // executed by the *DISPATCHER* thread

    d_nodeStatus = other;

    if ((other != bmqp_ctrlmsg::NodeStatus::E_AVAILABLE &&
         other != bmqp_ctrlmsg::NodeStatus::E_STOPPING) ||
        (self != bmqp_ctrlmsg::NodeStatus::E_AVAILABLE &&
         self != bmqp_ctrlmsg::NodeStatus::E_STOPPING)) {
        d_gatePush.close();
        d_gateAck.close();
        d_gatePut.close();
        d_gateConfirm.close();
    }
    else {
        // Both are either E_AVAILABLE or E_STOPPING
        d_gateAck.open();
        d_gateConfirm.open();

        if (other == bmqp_ctrlmsg::NodeStatus::E_AVAILABLE) {
            // Even if self is E_STOPPING, do allow PUTs.
            // Otherwise, broadcast PUTs can be lost in the following scenario:
            // This node sends StopRequest to a downstream while some broadcast
            // PUTs "cross" the StopRequest.

            d_gatePut.open();
            if (self == bmqp_ctrlmsg::NodeStatus::E_AVAILABLE) {
                d_gatePush.open();
            }
            else {
                // Do NOT process PUSH in the E_STOPPING state.
                d_gatePush.close();
            }
        }
        else {
            // But do NOT send to E_STOPPING upstream.
            d_gatePut.close();

            // Do NOT send PUSH to E_STOPPING upstream.
            d_gatePush.close();
        }
    }
}

inline void
ClusterNodeSession::onDispatcherEvent(const mqbi::DispatcherEvent& event)
{
    // executed by the *DISPATCHER* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_clusterNode_p);

    // The 'event' originates from the queue which the 'd_clusterNode_p' (or
    // 'this') has opened on this node.  The 'event' should be forwarded to
    // 'd_cluster_p' after 'event' has been populated with 'this'.  Note that
    // the only events expected here are PUSH and ACK, for now.

    mqbi::DispatcherEvent& ev = const_cast<mqbi::DispatcherEvent&>(event);
    switch (event.type()) {
    case mqbi::DispatcherEventType::e_PUSH: {
        ev.the<mqbevt::PushEvent>()->setClusterNode(d_clusterNode_p);
    } break;
    case mqbi::DispatcherEventType::e_ACK: {
        ev.the<mqbevt::AckEvent>()->setClusterNode(d_clusterNode_p);
    } break;
    case mqbi::DispatcherEventType::e_UNDEFINED: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_DISPATCHER: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_CALLBACK: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_CONTROL_MSG: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_CONFIRM: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_REJECT: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_PUT: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_CLUSTER_STATE: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_STORAGE: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_RECOVERY: BSLA_FALLTHROUGH;
    case mqbi::DispatcherEventType::e_REPLICATION_RECEIPT: BSLA_FALLTHROUGH;
    default: {
        BSLS_ASSERT_OPT(false && "Unexpected event type");
    } break;
    }
    d_cluster_p->onDispatcherEvent(event);
}

inline ClusterNodeSession::QueueHandleMap& ClusterNodeSession::queueHandles()
{
    return d_queueHandles;
}

// ACCESSORS
inline mqbi::Dispatcher* ClusterNodeSession::dispatcher()
{
    return d_cluster_p->dispatcher();
}

inline bmqu::GateKeeper& ClusterNodeSession::gatePut()
{
    return d_gatePut;
}

inline bmqu::GateKeeper& ClusterNodeSession::gateConfirm()
{
    return d_gateConfirm;
}

inline const mqbi::Dispatcher* ClusterNodeSession::dispatcher() const
{
    return d_cluster_p->dispatcher();
}

inline const mqbi::DispatcherClientData&
ClusterNodeSession::dispatcherClientData() const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_clusterNode_p);

    return d_cluster_p->dispatcherClientData();
}

inline bsl::string_view ClusterNodeSession::description() const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_cluster_p);
    BSLS_ASSERT_SAFE(d_clusterNode_p);

    return d_clusterNode_p->hostName();
}

inline mqbi::DispatcherClient* ClusterNodeSession::cluster() const
{
    return d_cluster_p;
}

inline mqbnet::ClusterNode* ClusterNodeSession::clusterNode() const
{
    return d_clusterNode_p;
}

inline bmqp_ctrlmsg::NodeStatus::Value ClusterNodeSession::nodeStatus() const
{
    return d_nodeStatus;
}

inline const bsl::shared_ptr<bmqst::StatContext>&
ClusterNodeSession::statContext() const
{
    return d_statContext_sp;
}

inline const bsl::vector<int>& ClusterNodeSession::primaryPartitions() const
{
    return d_primaryPartitions;
}

inline const ClusterNodeSession::QueueHandleMap&
ClusterNodeSession::queueHandles() const
{
    return d_queueHandles;
}

inline const bsl::shared_ptr<mqbi::QueueHandleRequesterContext>&
ClusterNodeSession::handleRequesterContext() const
{
    return d_queueHandleRequesterContext_sp;
}

}  // close package namespace
}  // close enterprise namespace

#endif
