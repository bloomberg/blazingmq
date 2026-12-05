// Copyright 2025 Bloomberg Finance L.P.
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

#include <mqba_authenticator.h>

#include <mqbscm_version.h>

/// Implementation Notes
///====================
/// The 'Authenticator' class manages both authentication and reauthentication
/// of incoming connections: it authenticates using the received
/// AuthenticationRequest and responds with an AuthenticationResponse.  Upon
/// successful authentication during initial connection, the negotiation
/// process continues.  All authentication operations are performed
/// asynchronously.  Outgoing connections are authenticated by the
/// 'AuthenticationClient' handed out by 'createAuthenticationClient'.

// MQB
#include <mqba_authenticationclient.h>
#include <mqbcfg_messages.h>
#include <mqbnet_authenticationcontext.h>
#include <mqbnet_initialconnectioncontext.h>
#include <mqbplug_authenticator.h>

// BMQ
#include <bmqex_systemexecutor.h>
#include <bmqio_channel.h>
#include <bmqio_status.h>
#include <bmqp_ctrlmsg_messages.h>
#include <bmqp_protocol.h>
#include <bmqp_schemaeventbuilder.h>
#include <bmqu_memoutstream.h>
#include <bmqu_printutil.h>
#include <bmqu_time.h>

// BDE
#include <ball_log.h>
#include <bdlb_scopeexit.h>
#include <bdlf_bind.h>
#include <bsl_memory.h>
#include <bsl_optional.h>
#include <bsl_ostream.h>
#include <bsl_vector.h>
#include <bslmt_threadattributes.h>
#include <bslmt_threadutil.h>
#include <bsls_timeinterval.h>

namespace BloombergLP {
namespace mqba {

// -------------------
// class Authenticator
// -------------------

int Authenticator::onAuthenticationRequest(
    bsl::ostream&                              errorDescription,
    mqbnet::InitialConnectionContext*          context_p,
    const bmqp_ctrlmsg::AuthenticationMessage& authenticationMsg)
{
    // executed by one of the *IO* threads

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(context_p);
    BSLS_ASSERT_SAFE(context_p->isIncoming());
    BSLS_ASSERT_SAFE(authenticationMsg.isAuthenticationRequestValue());

    BALL_LOG_DEBUG << "Received authentication message from '"
                   << context_p->channel().get() << "'";

    // Create an AuthenticationContext for that connection
    bsl::shared_ptr<mqbnet::AuthenticationContext> authenticationContext =
        bsl::allocate_shared<mqbnet::AuthenticationContext>(
            d_allocator_p,
            d_scheduler_p,
            context_p,  // initialConnectionContext
            authenticationMsg.authenticationRequest()
                .mechanism(),   // mechanism
            authenticationMsg,  // authenticationMessage
            context_p
                ->authenticationEncodingType(),  // authenticationEncodingType
            mqbnet::AuthenticationState::e_AUTHENTICATING  // state
        );

    context_p->setAuthenticationContext(authenticationContext);

    // Authenticate
    int rc = authenticateAsync(
        errorDescription,
        authenticationContext,
        context_p->channel(),
        context_p->state() == InitialConnectionState::e_ANON_AUTHENTICATING,
        false);

    return rc;
}

int Authenticator::sendAuthenticationResponse(
    bsl::ostream&                             errorDescription,
    int                                       authnRc,
    bsl::string_view                          errorMsg,
    const bsl::optional<bsls::Types::Uint64>& lifetimeMs,
    const bsl::shared_ptr<bmqio::Channel>&    channel,
    bmqp::EncodingType::Enum                  authenticationEncodingType)
{
    // executed by an *AUTHENTICATION* thread
    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS       = 0,
        rc_BUILD_FAILURE = -1,
        rc_WRITE_FAILURE = -2
    };

    // Build authentication response message
    bmqp_ctrlmsg::AuthenticationMessage   message;
    bmqp_ctrlmsg::AuthenticationResponse& response =
        message.makeAuthenticationResponse();

    response.status().code()    = authnRc;
    response.status().message() = errorMsg;

    if (authnRc != 0) {
        response.status().category() = bmqp_ctrlmsg::StatusCategory::E_REFUSED;
    }
    else {
        response.status().category() = bmqp_ctrlmsg::StatusCategory::E_SUCCESS;
        response.lifetimeMs()        = lifetimeMs;
    }

    // Send authentication response message
    bmqp::SchemaEventBuilder builder(d_blobSpPool_p,
                                     authenticationEncodingType,
                                     d_allocator_p);

    int rc = builder.setMessage(message, bmqp::EventType::e_AUTHENTICATION);
    if (rc != 0) {
        errorDescription << "Failed building AuthenticationMessage "
                         << "[rc: " << rc << ", message: " << message << "]";
        return rc_BUILD_FAILURE;  // RETURN
    }

    // Send authnResponse event
    bmqio::Status status;
    channel->write(&status, *builder.blob());
    if (!status) {
        errorDescription << "Failed sending AuthenticationMessage "
                         << "[status: " << status << ", message: " << message
                         << "]";
        return rc_WRITE_FAILURE;  // RETURN
    }

    return rc_SUCCESS;
}

int Authenticator::authenticateAsync(
    bsl::ostream&                          errorDescription,
    const AuthenticationContextSp&         context_sp,
    const bsl::shared_ptr<bmqio::Channel>& channel,
    bool                                   isDefaultAuthn,
    bool                                   isReauthn)
{
    // executed by one of the *IO* threads

    const int rc = d_threadPool.enqueueJob(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &Authenticator::authenticate,
                              this,
                              context_sp,
                              channel,
                              isDefaultAuthn,
                              isReauthn));

    if (rc != 0) {
        errorDescription << "Failed to enqueue authentication job for '"
                         << channel.get() << "' [rc: " << rc << "]";
    }

    return rc;
}

void Authenticator::authenticate(
    const AuthenticationContextSp&         context_sp,
    const bsl::shared_ptr<bmqio::Channel>& channel,
    bool                                   isDefaultAuthn,
    bool                                   isReauthn)
{
    // executed by an *AUTHENTICATION* thread

    // PRECONDITIONS
    BSLS_ASSERT(context_sp);

    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS                             = 0,
        rc_AUTHENTICATION_FAILED               = -1,
        rc_SCHEDULE_REAUTHN_FAILED             = -2,
        rc_SEND_AUTHENTICATION_RESPONSE_FAILED = -3,
        rc_NOT_AUTHENTICATING                  = -4,
    };

    int         rc = rc_SUCCESS;
    bsl::string error;

    // Set up error handler based on whether this is initial authn or reauthn
    bsl::optional<mqbnet::InitialConnectionEvent::Enum> event;
    bsl::optional<bdlb::ScopeExitAny>                   scopeGuard;

    if (isReauthn) {
        // For reauthentication: set up error guard to handle failures
        scopeGuard.emplace(bdlf::BindUtil::bind(
            &mqbnet::AuthenticationContext::onReauthenticationError,
            context_sp.get(),
            channel,
            bsl::ref(rc),
            bsl::ref(error)));
    }
    else {
        // For initial authentication: set up state machine transition
        event.emplace(InitialConnectionEvent::e_ERROR);
        scopeGuard.emplace(bdlf::BindUtil::bind(
            &mqbnet::InitialConnectionContext::handleEvent,
            context_sp->initialConnectionContext(),
            bsl::ref(error),
            bsl::ref(event.value()),
            bsl::monostate()));
    }

    // Skip authentication if the client disconnected while waiting in queue
    bmqp_ctrlmsg::AuthenticationMessage authenticationMessage(d_allocator_p);
    bmqp::EncodingType::Enum            encodingType;
    if (!context_sp->loadAuthenticationMessage(&authenticationMessage,
                                               &encodingType)) {
        BALL_LOG_WARN << "Skipping authentication for '" << channel->peerUri()
                      << "': client already disconnected";
        rc    = rc_NOT_AUTHENTICATING;
        error = "client already disconnected";
        return;  // RETURN
    }

    const bmqp_ctrlmsg::AuthenticationRequest& authenticationRequest =
        authenticationMessage.authenticationRequest();

    BALL_LOG_INFO << (isReauthn ? "Reauthenticating" : "Authenticating")
                  << " connection '" << channel.get() << "' with mechanism '"
                  << authenticationRequest.mechanism() << "'";

    // Authenticate
    bmqu::MemOutStream                             authnErrStream;
    bsl::shared_ptr<mqbplug::AuthenticationResult> result;
    mqbplug::AuthenticationData                    authenticationData(
        authenticationRequest.data().isNull()
            ? bsl::vector<char>()
            : authenticationRequest.data().value(),
        channel->peerUri());
    const bsls::Types::Int64 start   = bmqu::Time::highResolutionTimer();
    const int                authnRc = d_authnController_p->authenticate(
        authnErrStream,
        &result,
        authenticationRequest.mechanism(),
        authenticationData,
        d_allocator_p);
    const bsls::Types::Int64 elapsed = bmqu::Time::highResolutionTimer() -
                                       start;

    if (authnRc == 0) {
        BALL_LOG_INFO_BLOCK
        {
            BALL_LOG_OUTPUT_STREAM
                << "Authentication successful for connection '"
                << channel.get() << "': mechanism [ "
                << authenticationRequest.mechanism() << " ], lifetimeMs [ ";
            if (result && result->lifetimeMs().has_value()) {
                BALL_LOG_OUTPUT_STREAM << result->lifetimeMs().value();
            }
            else {
                BALL_LOG_OUTPUT_STREAM << "none";
            }
            BALL_LOG_OUTPUT_STREAM
                << " ], took: " << bmqu::PrintUtil::prettyTimeInterval(elapsed)
                << " (" << elapsed << " nanoseconds)";
        }
    }

    // For anonymous authentication, skip sending the response and proceed
    // directly to the next negotiation step
    if (isDefaultAuthn) {
        BSLS_ASSERT(!isReauthn);

        if (authnRc != 0) {
            error = authnErrStream.str();
        }
        else {
            event.value() = InitialConnectionEvent::e_AUTHN_SUCCESS;
        }

        // Set authentication result
        context_sp->setAuthenticationResult(result);

        return;  // RETURN
    }

    bmqu::MemOutStream sendResponseErrStream;

    if (authnRc != 0) {
        rc    = (authnRc * 10) + rc_AUTHENTICATION_FAILED;
        error = authnErrStream.str();

        BALL_LOG_WARN << "Authentication failed for connection '"
                      << channel.get() << "': mechanism [ "
                      << authenticationRequest.mechanism() << " ], error: '"
                      << authnErrStream.str() << "'";

        sendAuthenticationResponse(sendResponseErrStream,
                                   authnRc,
                                   authnErrStream.str(),
                                   bsl::nullopt,
                                   channel,
                                   encodingType);

        return;  // RETURN
    }

    // For reauthentication, the principal has to match the principal generated
    // after the initial authentication.
    if (isReauthn) {
        const bsl::shared_ptr<mqbplug::AuthenticationResult> previousResult =
            context_sp->authenticationResult();
        if (previousResult &&
            result->principal() != previousResult->principal()) {
            rc    = rc_AUTHENTICATION_FAILED;
            error = "Principal cannot change during reauthentication";

            sendAuthenticationResponse(sendResponseErrStream,
                                       -1,
                                       error,
                                       bsl::nullopt,
                                       channel,
                                       encodingType);
            return;  // RETURN
        }
    }

    // Set authentication result, state and schedule reauthentication timer
    context_sp->setAuthenticationResult(result);

    bmqu::MemOutStream scheduleErrStream;
    const int scheduleRc = context_sp->setAuthenticatedAndScheduleReauthn(
        scheduleErrStream,
        result->lifetimeMs(),
        channel);
    if (scheduleRc != 0) {
        rc    = (scheduleRc * 10) + rc_SCHEDULE_REAUTHN_FAILED;
        error = scheduleErrStream.str();

        sendAuthenticationResponse(sendResponseErrStream,
                                   scheduleRc,
                                   scheduleErrStream.str(),
                                   result->lifetimeMs(),
                                   channel,
                                   encodingType);
        return;  // RETURN
    }

    // Build successful authentication response and send it back to the client
    const int sendRc = sendAuthenticationResponse(sendResponseErrStream,
                                                  authnRc,
                                                  authnErrStream.str(),
                                                  result->lifetimeMs(),
                                                  channel,
                                                  encodingType);
    if (sendRc != 0) {
        rc    = (sendRc * 10) + rc_SEND_AUTHENTICATION_RESPONSE_FAILED;
        error = sendResponseErrStream.str();
        return;  // RETURN
    }

    if (isReauthn) {
        // For reauthentication, we're done
        scopeGuard->release();
        return;  // RETURN
    }
    else {
        // Transition to the next state
        event.value() = InitialConnectionEvent::e_AUTHN_SUCCESS;
    }
}

// CREATORS
Authenticator::Authenticator(
    mqbauthn::AuthenticationController* authnController,
    BlobSpPool*                         blobSpPool,
    bdlmt::EventScheduler*              scheduler,
    bslma::Allocator*                   allocator)
: d_allocator_p(allocator)
, d_authnController_p(authnController)
, d_threadPool(bslmt::ThreadAttributes(),
               mqbcfg::BrokerConfig::get().authentication().minThreads(),
               mqbcfg::BrokerConfig::get().authentication().maxThreads(),
               bsls::TimeInterval(120).totalMilliseconds(),  // idle time
               allocator)
, d_blobSpPool_p(blobSpPool)
, d_scheduler_p(scheduler)
, d_isStarted(false)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_allocator_p);
    BSLS_ASSERT_SAFE(d_authnController_p);
    BSLS_ASSERT_SAFE(d_blobSpPool_p);
    BSLS_ASSERT_SAFE(d_scheduler_p);
}

/// Destructor
Authenticator::~Authenticator()
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(!d_isStarted &&
                    "stop() must be called before destroying this object");
}

int Authenticator::start(bsl::ostream& errorDescription)
{
    if (d_isStarted) {
        errorDescription << "start() can only be called once on this object";
        return -1;
    }

    BALL_LOG_INFO << "Starting Authenticator";

    int rc = d_threadPool.start();
    if (rc != 0) {
        errorDescription << "Failed to start thread pool for Authenticator"
                         << "[rc: " << rc << "]";
        return rc;  // RETURN
    }

    d_isStarted = true;

    return 0;
}

void Authenticator::stop()
{
    if (!d_isStarted) {
        return;  // RETURN
    }

    d_isStarted = false;

    d_threadPool.stop();
}

int Authenticator::handleAuthentication(
    bsl::ostream&                              errorDescription,
    mqbnet::InitialConnectionContext*          context_p,
    const bmqp_ctrlmsg::AuthenticationMessage& authenticationMsg)
{
    // executed by one of the *IO* threads

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(context_p);
    BSLS_ASSERT_SAFE(!context_p->authenticationContext());

    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS             = 0,
        rc_HANDLE_MESSAGE_FAIL = -1,
        rc_INVALID_MESSAGE     = -2,
    };

    int rc = rc_SUCCESS;

    switch (authenticationMsg.selectionId()) {
    case bmqp_ctrlmsg::AuthenticationMessage::
        SELECTION_ID_AUTHENTICATION_REQUEST: {
        rc = onAuthenticationRequest(errorDescription,
                                     context_p,
                                     authenticationMsg);
    } break;  // BREAK
    default: {
        errorDescription
            << "Invalid authentication message received (unknown type): "
            << authenticationMsg;
        return rc_INVALID_MESSAGE;  // RETURN
    }
    }

    if (rc != rc_SUCCESS) {
        rc = (rc * 10) + rc_HANDLE_MESSAGE_FAIL;
    }

    return rc;
}

int Authenticator::handleReauthentication(
    bsl::ostream&                          errorDescription,
    const AuthenticationContextSp&         context,
    const bsl::shared_ptr<bmqio::Channel>& channel)
{
    // executed by one of the *IO* threads

    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS                 = 0,
        rc_REAUTHENTICATION_FAILED = -1,
    };

    bmqp_ctrlmsg::AuthenticationMessage authenticationMessage(d_allocator_p);
    bmqp::EncodingType::Enum            encodingType;
    if (!context->loadAuthenticationMessage(&authenticationMessage,
                                            &encodingType)) {
        errorDescription << "Authentication context is not authenticating";
        return rc_REAUTHENTICATION_FAILED;  // RETURN
    }

    if (!authenticationMessage.isAuthenticationRequestValue()) {
        errorDescription
            << "Authentication message is not an authentication request";
        return rc_REAUTHENTICATION_FAILED;  // RETURN
    }

    // The mechanism used to reauthenticate should be the same as the mechanism
    // used to authenticate initially.
    if (context->mechanism() !=
        authenticationMessage.authenticationRequest().mechanism()) {
        errorDescription << "Authentication mechanism mismatch";
        return rc_REAUTHENTICATION_FAILED;  // RETURN
    }

    int rc =
        authenticateAsync(errorDescription, context, channel, false, true);
    if (rc != 0) {
        rc = (rc * 10) + rc_REAUTHENTICATION_FAILED;
    }

    return rc;
}

bsl::shared_ptr<mqbnet::AuthenticationClient>
Authenticator::createAuthenticationClient(
    const bsl::shared_ptr<bmqio::Channel>& channel)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);

    if (!d_authnController_p->hasCredentialProvider()) {
        return bsl::shared_ptr<mqbnet::AuthenticationClient>();  // RETURN
    }

    return bsl::allocate_shared<AuthenticationClient>(
        d_allocator_p,
        d_authnController_p->credentialCb(),
        channel,
        d_blobSpPool_p,
        d_scheduler_p);
}

// ACCESSORS
const bsl::optional<mqbcfg::Credential>&
Authenticator::anonymousCredential() const
{
    return d_authnController_p->anonymousCredential();
}

}  // close package namespace
}  // close enterprise namespace
