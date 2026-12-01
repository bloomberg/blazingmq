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

#ifndef INCLUDED_MQBNET_AUTHENTICATIONCONTEXT
#define INCLUDED_MQBNET_AUTHENTICATIONCONTEXT

/// @file mqbnet_authenticationcontext.h
///
/// @brief Provide the context for authenticating connections.
///
/// An instance is created per connection being authenticated.  It tracks
/// the authentication state, the resulting principal, and (for the
/// initial pass) the associated InitialConnectionContext.

// MQB
#include <mqbplug_authenticator.h>

// BMQ
#include <bmqp_ctrlmsg_messages.h>
#include <bmqp_protocol.h>
#include <bmqu_sharedresource.h>

// BDE
#include <ball_log.h>
#include <bdlmt_eventscheduler.h>
#include <bsl_memory.h>
#include <bsl_ostream.h>
#include <bsl_string_view.h>
#include <bslma_allocator.h>
#include <bslmt_mutex.h>

namespace BloombergLP {

// FORWARD DECLARATION
namespace bmqio {
class Channel;
}
namespace mqbplug {
class AuthenticationResult;
}
namespace mqbnet {
class InitialConnectionContext;
}

namespace mqbnet {

// ===========================
// class AuthenticationContext
// ===========================

struct AuthenticationState {
    enum Enum {
        e_AUTHENTICATING = 0,  // Authentication is in progress.
        e_AUTHENTICATED,       // Authentication is completed.
        e_CLOSED               // Channel is closed.
    };

    // CLASS METHODS

    /// Write the string representation of the specified enumeration
    /// `value` to the specified output `stream`, and return a reference to
    /// `stream`.  Optionally specify an initial indentation `level`, whose
    /// absolute value is incremented recursively for nested objects.  If
    /// `level` is specified, optionally specify `spacesPerLevel`, whose
    /// absolute value indicates the number of spaces per indentation level
    /// for this and all of its nested objects.  If `level` is negative,
    /// suppress indentation of the first line.  If `spacesPerLevel` is
    /// negative, format the entire output on one line, suppressing all but
    /// the initial indentation (as governed by `level`).  See `toAscii`
    /// for what constitutes the string representation of a
    /// @bbref{AuthenticationState::Enum} value.
    static bsl::ostream& print(bsl::ostream&             stream,
                               AuthenticationState::Enum value,
                               int                       level          = 0,
                               int                       spacesPerLevel = 4);

    /// Return the non-modifiable string representation corresponding to
    /// the specified enumeration `value`, if it exists, and a unique
    /// (error) string otherwise.  The string representation of `value`
    /// matches its corresponding enumerator name with the `e_` prefix
    /// elided.  Note that specifying a `value` that does not match any of
    /// the enumerators will result in a string representation that is
    /// distinct from any of those corresponding to the enumerators, but is
    /// otherwise unspecified.
    static const char* toAscii(AuthenticationState::Enum value);

    /// Return true and fills the specified `out` with the enum value
    /// corresponding to the specified `str`, if valid, or return false and
    /// leave `out` untouched if `str` doesn't correspond to any value of
    /// the enum.
    static bool fromAscii(AuthenticationState::Enum* out,
                          const bsl::string_view     str);
};

// FREE OPERATORS

/// Format the specified `value` to the specified output `stream` and return
/// a reference to the modifiable `stream`.
bsl::ostream& operator<<(bsl::ostream&             stream,
                         AuthenticationState::Enum value);

/// VST for the context associated with a connection being authenticated.
class AuthenticationContext {
  private:
    // CLASS-SCOPE CATEGORY
    BALL_LOG_SET_CLASS_CATEGORY("MQBNET.AUTHENTICATIONCONTEXT");

  public:
    // TYPES
    typedef bdlmt::EventScheduler::EventHandle EventHandle;

  private:
    // DATA

    /// Allocator to use.
    bslma::Allocator* d_allocator_p;

    /// Scheduler used to schedule and cancel the reauthentication timer.
    bdlmt::EventScheduler* d_scheduler_p;

    /// Used to make sure no callback is invoked on a destroyed object.
    bmqu::SharedResource<AuthenticationContext> d_self;

    /// Mutex protecting the state, reauthentication timer handle,
    /// authentication result, and authentication message.
    mutable bslmt::Mutex d_mutex;

    /// The authentication result to be used for authorization.  It is first
    /// set during the initial authentication, and can be updated later during
    /// reauthentication.
    bsl::shared_ptr<mqbplug::AuthenticationResult> d_authenticationResultSp;

    /// Handle to the reauthentication timer event, if any.
    EventHandle d_timeoutHandle;

    /// Authentication State.
    AuthenticationState::Enum d_state;

    /// The initial connection context associated with this authentication
    /// context.  It is set during the initial authentication, and is null for
    /// reauthentication.
    InitialConnectionContext* d_initialConnectionContext_p;

    /// The authentication mechanism used for this authentication context.
    /// E.g., "Basic", "JWT", etc.  It is set during the initial
    /// authentication, and is used to validate the mechanism used during
    /// reauthentication.
    bsl::string d_mechanism;

    /// The authentication message received during authentication.  This is
    /// held temporarily and cleared after authentication completes.
    bmqp_ctrlmsg::AuthenticationMessage d_authenticationMessage;

    /// The encoding type used for sending authentication responses.  The value
    /// matches the encoding type set by the client during authentication and
    /// reauthentication and ensures that the response is sent using the same
    /// encoding.
    bmqp::EncodingType::Enum d_encodingType;

  private:
    // NOT IMPLEMENTED

    /// Copy constructor and assignment operator are not implemented.
    AuthenticationContext(const AuthenticationContext&);  // = delete;
    AuthenticationContext&
    operator=(const AuthenticationContext&);  // = delete;

  public:
    // TRAITS
    BSLMF_NESTED_TRAIT_DECLARATION(AuthenticationContext,
                                   bslma::UsesBslmaAllocator)
    // CREATORS
    AuthenticationContext(
        bdlmt::EventScheduler*                     scheduler,
        InitialConnectionContext*                  initialConnectionContext,
        bsl::string_view                           mechanism,
        const bmqp_ctrlmsg::AuthenticationMessage& authenticationMessage,
        bmqp::EncodingType::Enum                   authenticationEncodingType,
        AuthenticationState::Enum                  state,
        bslma::Allocator*                          allocator = 0);

    ~AuthenticationContext();

    // MANIPULATORS

    /// Set the authentication result to the specified `value`.  This method
    /// may be called concurrently with `authenticationResult()`.
    void setAuthenticationResult(
        const bsl::shared_ptr<mqbplug::AuthenticationResult>& value);

    void resetAuthenticationMessage();

    /// @brief Mark as authenticated and schedule a reauthentication timer.
    /// @param[out] errorDescription Populated with details on failure.
    /// @param lifetimeMs Duration after which reauthentication is required.
    /// @param channel_sp Channel closed on reauthentication timeout or error.
    /// @return 0 on success, and a non-zero value on failure.
    int setAuthenticatedAndScheduleReauthn(
        bsl::ostream&                             errorDescription,
        const bsl::optional<bsls::Types::Uint64>& lifetimeMs,
        const bsl::shared_ptr<bmqio::Channel>&    channel_sp);

    /// @brief Close the channel on reauthentication timeout.
    ///
    /// Close the channel referenced by `channel_wp`, indicating that
    /// reauthentication was not received in time.  A weak reference is held so
    /// the pending timer does not extend the channel's lifetime; do nothing if
    /// the channel has already been destroyed.
    ///
    /// @param channel_wp Weak reference to the channel to close.
    /// @param timeoutMs  The reauthentication window, in milliseconds, that
    ///                   elapsed without a reauthentication request.
    void
    onReauthenticationTimeout(const bsl::weak_ptr<bmqio::Channel>& channel_wp,
                              bsls::Types::Uint64                  timeoutMs);

    /// Close the specified `channel_sp` with the specified `errorCode` and
    /// `errorDescription`, indicating a reauthentication error for the
    /// current context.
    void
    onReauthenticationError(const bsl::shared_ptr<bmqio::Channel>& channel_sp,
                            int                                    errorCode,
                            const bsl::string& errorDescription);

    /// @brief Stop reauthenticating the channel that is closing.  This context
    ///        cannot be reauthenticated afterwards.  May be called more than
    ///        once.
    void close();

    /// @brief Attempt to begin reauthentication with the specified
    ///        `authenticationMessage` and `encodingType`.
    ///
    /// The message and the encoding are adopted only if reauthentication
    /// starts, so that a request arriving while another one is in flight
    /// cannot disturb it.
    ///
    /// @param authenticationMessage The request to authenticate.
    /// @param encodingType The encoding to answer the request with.
    ///
    /// @return true if reauthentication started, or false if this context is
    ///         already authenticating, closed, or not yet authenticated.
    bool tryStartReauthentication(
        const bmqp_ctrlmsg::AuthenticationMessage& authenticationMessage,
        bmqp::EncodingType::Enum                   encodingType);

    // ACCESSORS

    /// Return a shared pointer to the current authentication result.
    bsl::shared_ptr<mqbplug::AuthenticationResult>
    authenticationResult() const;

    /// Return a view of the authentication mechanism that was used.
    bsl::string_view mechanism() const;

    /// @brief Load the authentication message being processed and the
    ///        encoding type to answer it with.
    ///
    /// The state is checked and the values are copied under the same lock,
    /// since the context may be closed concurrently by an IO thread.
    ///
    /// @param[out] message      Loaded with the authentication message.
    /// @param[out] encodingType Loaded with the response encoding type.
    ///
    /// @return true on success, or false, leaving the outputs unmodified, if
    ///         this context is not authenticating (e.g., it was closed).
    bool
    loadAuthenticationMessage(bmqp_ctrlmsg::AuthenticationMessage* message,
                              bmqp::EncodingType::Enum* encodingType) const;

    InitialConnectionContext* initialConnectionContext();
};

}  // close package namespace

// --------------------------
// struct AuthenticationState
// --------------------------

// FREE OPERATORS
inline bsl::ostream&
mqbnet::operator<<(bsl::ostream&                     stream,
                   mqbnet::AuthenticationState::Enum value)
{
    return AuthenticationState::print(stream, value, 0, -1);
}

}  // close enterprise namespace

#endif
