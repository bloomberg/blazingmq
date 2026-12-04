// Copyright 2022-2023 Bloomberg Finance L.P.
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

#ifndef INCLUDED_MQBA_ADMINSESSION
#define INCLUDED_MQBA_ADMINSESSION

/// @file mqba_adminsession.h
///
/// @brief Provide a session for interaction with BlazingMQ broker admin
/// clients.
///
/// This component provides a mechanism, @bbref{mqba::AdminSession}, that
/// allows BlazingMQ broker to send and receive messages from an admin
/// connected to the broker.  @bbref{mqba::AdminSessionState} is a value
/// semantic type holding the state associated to an 'mqba::Session'.

// MQB
#include <mqbi_dispatcher.h>
#include <mqbi_queue.h>
#include <mqbnet_session.h>

// BMQ
#include <bmqp_schemaeventbuilder.h>

#include <bmqio_channel.h>
#include <bmqu_sharedresource.h>

// BDE
#include <bdlbb_blob.h>
#include <bdlcc_objectpool.h>
#include <bdlcc_sharedobjectpool.h>
#include <bsl_functional.h>
#include <bsl_memory.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bsl_utility.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_nestedtraitdeclaration.h>
#include <bsls_assert.h>
#include <bsls_keyword.h>
#include <bsls_types.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace bslmt {
class Semaphore;
}
namespace bmqp {
class Event;
}
namespace mqbi {
class Authorizer;
}
namespace mqbplug {
class AuthenticationResult;
}

namespace mqba {

// =========================
// struct AdminSessionState
// =========================

/// VST representing the state of a session
struct AdminSessionState {
  public:
    // TYPES

    /// Pool of shared pointers to Blobs
    typedef bdlcc::SharedObjectPool<
        bdlbb::Blob,
        bdlcc::ObjectPoolFunctors::DefaultCreator,
        bdlcc::ObjectPoolFunctors::RemoveAll<bdlbb::Blob> >
        BlobSpPool;

  public:
    // PUBLIC DATA

    /// Allocator to use.
    bslma::Allocator* d_allocator_p;

    /// Dispatcher client data associated to this session.
    mqbi::DispatcherClientData d_dispatcherClientData;

    /// Pool of shared pointers to blobs to use.
    BlobSpPool* d_blobSpPool_p;

    /// Builder for schema messages.  To be used only in client dispatcher
    /// thread.
    bmqp::SchemaEventBuilder d_schemaEventBuilder;

  private:
    // NOT IMPLEMENTED

    /// Copy constructor and assignment operator are not implemented.
    AdminSessionState(const AdminSessionState&);             // = delete;
    AdminSessionState& operator=(const AdminSessionState&);  // = delete;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(AdminSessionState,
                                   bslma::UsesBslmaAllocator)

    // CREATORS

    /// Constructor of a new session state using the specified `dispatcher` and
    /// `blobSpPool`.  The specified `encodingType` is the encoding which the
    /// schema event builder will use.  Memory allocations are performed using
    /// the specified `allocator`.
    AdminSessionState(BlobSpPool*              blobSpPool,
                      bmqp::EncodingType::Enum encodingType,
                      bslma::Allocator*        allocator);
};

// ==================
// class AdminSession
// ==================

/// A session with a BlazingMQ admin application
class AdminSession : public mqbnet::Session, public mqbi::DispatcherClient {
  private:
    // DATA

    /// This object is used to avoid executing a callback if the session has
    /// been destroyed: this is *ONLY* to be used with the callbacks that will
    /// be called from outside of the dispatcher's thread.
    bmqu::SharedResource<AdminSession> d_self;

    /// Show whether the session is running.
    bool d_running;

    /// Negotiation message received from the remote peer.
    bmqp_ctrlmsg::NegotiationMessage d_negotiationMessage;

    /// Raw pointer to the right field in `d_negotiationMessage` (depending on
    /// whether it's a `client` or a `broker`).
    bmqp_ctrlmsg::ClientIdentity* d_clientIdentity_p;

    /// Short identifier for this session.
    bsl::string d_description;

    /// Channel associated to this session.
    bsl::shared_ptr<bmqio::Channel> d_channel_sp;

    /// The state associated to this session.
    AdminSessionState d_state;

    /// The authorizer to use for this session
    bsl::shared_ptr<mqbi::Authorizer> d_authorizer_sp;

    /// The result of the initial peer authentication, used to authorize
    /// commands.  Reauthentication cannot change the principal, so this
    /// result stays valid for authorization; its `lifetimeMs` is not used.
    bsl::shared_ptr<mqbplug::AuthenticationResult> d_authnResult_sp;

    /// The callback to invoke on received admin command.
    mqbnet::Session::AdminCommandEnqueueCb d_adminCb;

  private:
    // NOT IMPLEMENTED

    /// Copy constructor and assignment operator are not implemented.
    AdminSession(const AdminSession&);             // = delete;
    AdminSession& operator=(const AdminSession&);  // = delete;

  private:
    // PRIVATE MANIPULATORS

    /// Initiate the shutdown of the session and invoke the specified
    /// `callback` upon completion of (asynchronous) shutdown sequence.
    void initiateShutdownDispatched(const ShutdownCb& callback);

    /// @brief Enqueue the admin command for execution if it is authorized,
    ///        or reply with an error otherwise.
    ///
    /// @param adminCmdCtrlMsg The control message holding the admin command.
    void
    enqueueAdminCommand(const bmqp_ctrlmsg::ControlMessage& adminCmdCtrlMsg);

    /// Queue admin command results sending back to the admin client.  Can
    /// be called from any thread.  The specified `adminCommandCtrlMsg` is
    /// the initial control message containing admin command, that has been
    /// executed, `rc` is a return code representing success or error in
    /// admin command execution, `commandExecResults` is the command
    /// execution results that can be structured, non-structured or just
    /// an error message text.
    void onProcessedAdminCommand(
        const bmqp_ctrlmsg::ControlMessage& adminCommandCtrlMsg,
        int                                 rc,
        const bsl::string&                  commandExecResults);

    /// Do form the AdminCommandResponse message and send it to the admin
    /// client in response to the specified `adminCommandCtrlMsg` with the
    /// `commandExecResults` text response.
    void finalizeAdminCommand(
        const bmqp_ctrlmsg::ControlMessage& adminCommandCtrlMsg,
        const bsl::string&                  commandExecResults);

    /// Internal method to send the constructed schema message, stored in
    /// the session state, to the client.  *All* send operations from
    /// session should use this method, so it will reset the schema event
    /// builder after sending.
    void sendPacket();

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(AdminSession, bslma::UsesBslmaAllocator)

  public:
    // CREATORS

    /// @brief Create a new session associated to the `channel`.
    ///
    /// @param channel The channel of this session.
    /// @param negotiationMessage The identity received from the peer
    ///                           during negotiation.
    /// @param sessionDescription The short description of this session.
    /// @param dispatcher The dispatcher to use.
    /// @param blobSpPool The blob pool to use.
    /// @param adminEnqueueCb Callback to enqueue admin commands for
    ///                       execution.
    /// @param authorizer The authorizer to use.
    /// @param authnResult The result of the peer authentication.
    /// @param allocator The allocator to use.
    explicit AdminSession(
        const bsl::shared_ptr<bmqio::Channel>&        channel,
        const bmqp_ctrlmsg::NegotiationMessage&       negotiationMessage,
        bsl::string_view                              sessionDescription,
        mqbi::Dispatcher*                             dispatcher,
        AdminSessionState::BlobSpPool*                blobSpPool,
        const mqbnet::Session::AdminCommandEnqueueCb& adminEnqueueCb,
        const bsl::shared_ptr<mqbi::Authorizer>&      authorizer,
        const bsl::shared_ptr<mqbplug::AuthenticationResult>& authnResult,
        bslma::Allocator*                                     allocator);

    /// Destructor
    ~AdminSession() BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS
    //   (virtual: mqbnet::Session)

    /// Admin session doesn't use flushing mechanism, this method is defined
    /// only to fit the interface.
    void flush() BSLS_KEYWORD_OVERRIDE;

    /// Initiate the shutdown of the session and invoke the specified
    /// `callback` upon completion of (asynchronous) shutdown sequence.
    void initiateShutdown(const ShutdownCb& callback) BSLS_KEYWORD_OVERRIDE;

    /// Make the session abandon any work it has.
    void invalidate() BSLS_KEYWORD_OVERRIDE;

    /// Process the specified `event` received from the optionally specified
    /// `source` node.  Note that this method is the entry point for all
    /// incoming events coming from the remote peer.
    void processEvent(const bmqp::Event&   event,
                      mqbnet::ClusterNode* source = 0) BSLS_KEYWORD_OVERRIDE;

    /// Method invoked when the channel associated with the session is going
    /// down.  The session object will be destroyed once the specified
    /// `session` goes out of scope.  The specified `isBrokerShutdown`
    /// indicates if the channel is going down from a shutdown.  This method
    /// is executed on the IO thread, so if the session object's destruction
    /// must execute some long synchronous or heavy operation, it could
    /// offload it to a separate thread, passing in the `session` to prevent
    /// destruction of the session object until the shutdown sequence
    /// completes.
    void tearDown(const bsl::shared_ptr<void>& session,
                  bool isBrokerShutdown) BSLS_KEYWORD_OVERRIDE;

    /// @brief Implementation of the teardown process on the client dispatcher
    /// thread.
    ///
    /// Invalidate the session so that no further asynchronous callback is
    /// dispatched, then enqueue a final dispatcher event holding the specified
    /// `session` alive so that any callback that was dispatched before
    /// invalidation is processed before the session is destroyed, and post on
    /// the specified `semaphore` once done.
    ///
    /// @param semaphore The semaphore to post once the teardown work is done.
    /// @param session   A keep-alive handle to this session, kept alive until
    ///                  the client dispatcher queue has been drained.
    void tearDownImpl(bslmt::Semaphore*            semaphore,
                      const bsl::shared_ptr<void>& session);

    // MANIPULATORS
    //   (virtual: mqbi::DispatcherClient)

    /// Process the specified `event` routed by the dispatcher to this
    /// instance.  Dispatcher guarantees that all events to this instance
    /// are dispatched in a single thread.
    void onDispatcherEvent(const mqbi::DispatcherEvent& event)
        BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS
    //  (virtual: mqbnet::Session)

    /// Return the channel associated to this session.
    bsl::shared_ptr<bmqio::Channel> channel() const BSLS_KEYWORD_OVERRIDE;

    /// Return the clusterNode associated to this session, or 0 if there are
    /// none.
    mqbnet::ClusterNode* clusterNode() const BSLS_KEYWORD_OVERRIDE;

    // ACCESSORS
    //   (virtual: mqbnet::Session)

    /// Return a printable description of the client (e.g. for logging).
    bsl::string_view description() const BSLS_KEYWORD_OVERRIDE;

    /// Return a reference not offering modifiable access to the negotiation
    /// message received from the remote peer of this session during the
    /// negotiation phase.
    const bmqp_ctrlmsg::NegotiationMessage&
    negotiationMessage() const BSLS_KEYWORD_OVERRIDE;

    // MANIPULATORS
    //   (virtual: mqbi::DispatcherClient)

    /// Return a pointer to the dispatcher this client is associated with.
    mqbi::Dispatcher* dispatcher() BSLS_KEYWORD_OVERRIDE;

    /// Return a reference to the dispatcherClientData.
    mqbi::DispatcherClientData& dispatcherClientData() BSLS_KEYWORD_OVERRIDE;

    // ACCESSORS
    //   (virtual: mqbi::DispatcherClient)

    /// Return a pointer to the dispatcher this client is associated with.
    const mqbi::Dispatcher* dispatcher() const BSLS_KEYWORD_OVERRIDE;

    const mqbi::DispatcherClientData&
    dispatcherClientData() const BSLS_KEYWORD_OVERRIDE;
};

// ============================================================================
//                             INLINE DEFINITIONS
// ============================================================================

// -------------------
// class AdminSession
// -------------------

// MANIPULATORS
inline bsl::shared_ptr<bmqio::Channel> AdminSession::channel() const
{
    return d_channel_sp;
}

inline mqbnet::ClusterNode* AdminSession::clusterNode() const
{
    // A AdminSession has no cluster node associated
    return 0;
}

inline bsl::string_view AdminSession::description() const
{
    return d_description;
}

inline mqbi::Dispatcher* AdminSession::dispatcher()
{
    return d_state.d_dispatcherClientData.dispatcher();
}

inline const bmqp_ctrlmsg::NegotiationMessage&
AdminSession::negotiationMessage() const
{
    return d_negotiationMessage;
}

inline const mqbi::Dispatcher* AdminSession::dispatcher() const
{
    return d_state.d_dispatcherClientData.dispatcher();
}

inline const mqbi::DispatcherClientData&
AdminSession::dispatcherClientData() const
{
    return d_state.d_dispatcherClientData;
}

inline mqbi::DispatcherClientData& AdminSession::dispatcherClientData()
{
    return d_state.d_dispatcherClientData;
}

}  // close package namespace
}  // close enterprise namespace

#endif
