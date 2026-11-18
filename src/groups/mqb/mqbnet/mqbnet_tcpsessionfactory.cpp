// Copyright 2015-2023 Bloomberg Finance L.P.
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

#include <mqbnet_tcpsessionfactory.h>

#include <mqbscm_version.h>
/// Implementation Notes
///====================
/// When a channel is being created, the following methods are always called,
/// in order, regardless of the success or failure of the negotiation:
/// - `channelStateCallback`
/// - `negotiate`
/// - `initialConnectionComplete`
///
/// When a channel goes down, `onClose()` is the only method being invoked.

// MQB
#include <mqbcfg_brokerconfig.h>
#include <mqbcfg_messages.h>
#include <mqbcfg_tcpinterfaceconfigvalidator.h>
#include <mqbnet_authenticationclient.h>
#include <mqbnet_authenticationcontext.h>
#include <mqbnet_authenticator.h>
#include <mqbnet_cluster.h>
#include <mqbnet_initialconnectioncontext.h>
#include <mqbnet_negotiationcontext.h>
#include <mqbnet_session.h>
#include <mqbstat_statcontroller.h>

// BMQ
#include <bmqex_executionutil.h>
#include <bmqex_sequentialcontext.h>
#include <bmqex_systemexecutor.h>
#include <bmqio_channelfactory.h>
#include <bmqio_channelfactorypipeline.h>
#include <bmqio_channelutil.h>
#include <bmqio_connectoptions.h>
#include <bmqio_ntcchannel.h>
#include <bmqio_ntcchannelfactory.h>
#include <bmqio_reconnectingchannelfactory.h>
#include <bmqio_resolveutil.h>
#include <bmqio_resolvingchannelfactory.h>
#include <bmqio_statchannel.h>
#include <bmqio_statchannelfactory.h>
#include <bmqio_status.h>
#include <bmqio_tcpendpoint.h>
#include <bmqp_event.h>
#include <bmqp_heartbeatmonitor.h>
#include <bmqp_protocol.h>
#include <bmqp_protocolutil.h>
#include <bmqst_statcontext.h>
#include <bmqu_blob.h>
#include <bmqu_memoutstream.h>
#include <bmqu_printutil.h>
#include <bmqu_time.h>
#include <bmqu_weakmemfn.h>

// BDE
#include <ball_log.h>
#include <bdlb_scopeexit.h>
#include <bdlb_string.h>
#include <bdlbb_blobutil.h>
#include <bdlf_bind.h>
#include <bdlf_placeholder.h>
#include <bdlma_localsequentialallocator.h>
#include <bdlt_timeunitratio.h>
#include <bsl_algorithm.h>
#include <bsl_cstdlib.h>
#include <bsl_iostream.h>
#include <bsl_limits.h>
#include <bsl_memory.h>
#include <bsl_utility.h>
#include <bsl_vector.h>
#include <bsla_annotations.h>
#include <bslalg_swaputil.h>
#include <bslmf_movableref.h>
#include <bslmt_lockguard.h>
#include <bslmt_once.h>
#include <bslmt_threadattributes.h>
#include <bslmt_threadutil.h>
#include <bsls_keyword.h>
#include <bsls_performancehint.h>
#include <bsls_platform.h>
#include <bsls_systemclocktype.h>
#include <bsls_systemtime.h>
#include <bsls_timeinterval.h>
#include <bsls_types.h>

// NTC
#include <ntcf_system.h>
#include <ntsa_error.h>
#include <ntsa_ipaddress.h>

namespace BloombergLP {
namespace mqbnet {

const char* TCPSessionFactory::k_CHANNEL_PROPERTY_PEER_IP = "tcp.peer.ip";
const char* TCPSessionFactory::k_CHANNEL_PROPERTY_LOCAL_PORT =
    "tcp.local.port";
const char* TCPSessionFactory::k_CHANNEL_PROPERTY_CHANNEL_ID =
    "channelpool.channel.id";
const char* TCPSessionFactory::k_CHANNEL_STATUS_CLOSE_REASON =
    "reason.brokershutdown";

namespace {

BALL_LOG_SET_NAMESPACE_CATEGORY("MQBNET.TCPSESSIONFACTORY");

// UTILITY FUNCTIONS

void setCurrentThreadNameOnce(const bsl::string& value)
{
    static BSLS_KEYWORD_THREAD_LOCAL bool s_named = false;

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!s_named)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        bslmt::ThreadUtil::setThreadName(value);
        s_named = true;
    }
}

const int k_CONNECT_INTERVAL     = 2;
const int k_SESSION_DESTROY_WAIT = 20;
// Maximum time to wait (in seconds) for all session to be destroyed
// during stop sequence.
const int k_CLIENT_CLOSE_WAIT = 20;
// Time to wait incrementally (in seconds) for all clients and
// proxies to be destroyed during stop sequence.

int calculateInitialMissedHbCounter(const mqbcfg::TcpInterfaceConfig& config)
{
    // Calculate the value with which 'ChannelInfo.d_missedHeartbeatCounter'
    // should be initialized when a channel is established.  We want to give
    // the peer a grace of 3 minutes before we take into account peer's
    // heartbeats.  This is needed so that if the peer is just starting up and
    // is doing heavy lifting (connecting and negotiating with 100s of other
    // peers, syncing storage files, etc), it has enough time to initiate the
    // logic of periodic heartbeats.  Specifically, if the peer connected to
    // self node, it will schedule periodic heartbeat event only after it has
    // received and processed negotiation response from self node (the
    // 'server').  This can take several seconds, specially if peer's IO
    // threads are busy with other connections as well.

    // Based on this formula:
    //..
    //  MaxInactivityIntervalSec = MissedHbCount * HbIntervalSec
    //..
    // we calculate initial value of 'MissedHbCount' like so (taking into
    // account the possibility of overflow):

    const int retVal = bsl::min(
        bsl::numeric_limits<int>::max(),
        static_cast<int>((3 * bdlt::TimeUnitRatio::k_MS_PER_M) /
                         config.heartbeatIntervalMs()));

    return -retVal;
}

/// Callback invoked when the specified `channel` is created, as a result of
/// the operation with the specified `operationHandle`.  This is used to set
/// a property on the channel, that higher levels (such as the
/// `SessionNegotiator` can extract and leverage).
void ntcChannelPreCreation(
    const bsl::shared_ptr<bmqio::NtcChannel>& channel,
    BSLA_MAYBE_UNUSED const bsl::shared_ptr<bmqio::ChannelFactory::OpHandle>&
                            operationHandle)
{
    ntsa::Endpoint peerEndpoint   = channel->peerEndpoint();
    ntsa::Endpoint sourceEndpoint = channel->sourceEndpoint();

    if (peerEndpoint.isIp() && peerEndpoint.ip().host().isV4()) {
        channel->properties().set(
            TCPSessionFactory::k_CHANNEL_PROPERTY_PEER_IP,
            static_cast<int>(peerEndpoint.ip().host().v4().value()));
    }

    if (sourceEndpoint.isIp()) {
        channel->properties().set(
            TCPSessionFactory::k_CHANNEL_PROPERTY_LOCAL_PORT,
            static_cast<int>(sourceEndpoint.ip().port()));
    }

    channel->properties().set(TCPSessionFactory::k_CHANNEL_PROPERTY_CHANNEL_ID,
                              channel->channelId());
}

/// Create the ntca::InterfaceConfig to use given the specified
/// `tcpConfig`
ntca::InterfaceConfig
ntcCreateInterfaceConfig(const mqbcfg::TcpInterfaceConfig& tcpConfig)
{
    ntca::InterfaceConfig config;

    config.setThreadName("mqbnet");

    config.setMinThreads(tcpConfig.ioThreads());
    config.setMaxThreads(tcpConfig.ioThreads());
    config.setMaxConnections(tcpConfig.maxConnections());

    config.setWriteQueueLowWatermark(tcpConfig.lowWatermark());
    config.setWriteQueueHighWatermark(tcpConfig.highWatermark());

    config.setAcceptGreedily(false);
    config.setSendGreedily(false);
    config.setReceiveGreedily(false);

    config.setNoDelay(true);
    config.setKeepAlive(true);
    config.setKeepHalfOpen(false);

    return config;
}

/// Load into the specified `resolvedUri` the reverse-DNS resolved URI of
/// the remote peer represented by the specified `baseChannel`.  This is a
/// thin wrapper around the default DNS resolution from
/// `bmqio::ResolvingChannelFactoryUtil` that just adds final resolution
/// logging with time instrumentation.
void monitoredDNSResolution(bsl::string*          resolvedUri,
                            const bmqio::Channel& baseChannel)
{
    const bsls::Types::Int64 start = bmqu::Time::highResolutionTimer();

    bmqio::ResolvingChannelFactoryUtil::defaultResolutionFn(
        resolvedUri,
        baseChannel,
        &bmqio::ResolveUtil::getDomainName,
        true);

    const bsls::Types::Int64 end = bmqu::Time::highResolutionTimer();

    BALL_LOG_INFO << "Channel " << static_cast<const void*>(&baseChannel)
                  << " with remote peer " << baseChannel.peerUri()
                  << " resolved to '" << *resolvedUri << "' (took: "
                  << bmqu::PrintUtil::prettyTimeInterval(end - start) << ", "
                  << (end - start) << " nanoseconds)";
    // NOTE: cast the channel to actually just print the address and not the
    //       overload << operator.  The channel's address printed here is that
    //       one of the 'bmqio::TcpChannel', while application will actually
    //       only see the 'bmqio::ResolvingChannelFactory_Channel'.
}

bool isClientOrProxy(const mqbnet::Session* session)
{
    return mqbnet::ClusterUtil::isClientOrProxy(session->negotiationMessage());
}

/// A predicate functor for comparing a [mqbcfg::TcpInterfaceListener] by their
/// `port()` member.
struct PortMatcher {
    int d_port;

    PortMatcher(int port)
    : d_port(port)
    {
    }

    bool operator()(const mqbcfg::TcpInterfaceListener& listener)
    {
        return listener.port() == d_port;
    }
};

/// Helpers for building ChannelFactoryPipeline's
struct ChannelFactoryBuilders {
    typedef bmqio::ChannelFactoryPipeline::ChannelFactorySP ChannelFactorySP;

    static bsl::shared_ptr<bmqio::NtcChannelFactory>
    ntcChannelFactory(bslma::Allocator*            allocator,
                      const ntca::InterfaceConfig& interfaceConfig,
                      bdlbb::BlobBufferFactory*    blobBufferFactory)
    {
        bsl::shared_ptr<bmqio::NtcChannelFactory> factory =
            bsl::allocate_shared<bmqio::NtcChannelFactory>(allocator,
                                                           interfaceConfig,
                                                           blobBufferFactory);
        factory->onCreate(bdlf::BindUtil::bind(&ntcChannelPreCreation,
                                               bdlf::PlaceHolders::_1,
                                               bdlf::PlaceHolders::_2));
        return factory;
    }

    static ChannelFactorySP resolvingChannelFactory(
        bslma::Allocator*                                allocator,
        ChannelFactorySP&                                prev,
        const bsl::shared_ptr<bmqex::SequentialContext>& resolutionContext_sp)
    {
        return bsl::allocate_shared<bmqio::ResolvingChannelFactory>(
            allocator,
            bmqio::ResolvingChannelFactoryConfig(
                prev.get(),
                bmqex::ExecutionPolicyUtil::neverBlocking().useExecutor(
                    resolutionContext_sp->executor()))
                .resolutionFn(bdlf::BindUtil::bind(
                    &monitoredDNSResolution,
                    bdlf::PlaceHolders::_1,   // resolvedUri
                    bdlf::PlaceHolders::_2))  // channel
        );
    }

    static ChannelFactorySP
    reconnectingChannelFactory(bslma::Allocator*      allocator,
                               ChannelFactorySP&      prev,
                               bdlmt::EventScheduler* scheduler)
    {
        return bsl::allocate_shared<bmqio::ReconnectingChannelFactory>(
            allocator,
            bmqio::ReconnectingChannelFactoryConfig(prev.get(), scheduler)
                .setReconnectIntervalFn(bdlf::BindUtil::bind(
                    &bmqio::ReconnectingChannelFactoryUtil::
                        defaultConnectIntervalFn,
                    bdlf::PlaceHolders::_1,        // interval
                    bdlf::PlaceHolders::_2,        // options
                    bdlf::PlaceHolders::_3,        // timeSinceLastAttempt
                    bsls::TimeInterval(3 * 60.0),  // resetReconnectTime
                    bsls::TimeInterval(30.0)))     // maxInterval
        );
    }

    static ChannelFactorySP statChannelFactory(
        bslma::Allocator* allocator,
        ChannelFactorySP& prev,
        const bmqio::StatChannelFactoryConfig::StatContextCreatorFn&
            statContextCreator)
    {
        return bsl::allocate_shared<bmqio::StatChannelFactory>(
            allocator,
            bmqio::StatChannelFactoryConfig(prev.get(), statContextCreator));
    }
};

}  // close unnamed namespace

// -----------------------------------------
// struct TCPSessionFactory_OperationContext
// -----------------------------------------

/// Structure holding a context associated to each individual call to either
/// `listen` or `connect`.
struct TCPSessionFactory_OperationContext {
    TCPSessionFactory::ResultCallback d_resultCb;
    // Callback to invoke when a session is
    // created/failed.

    bool d_isIncoming;
    // True if for incoming session (i.e., associated to
    // a 'listen' operation); false for an outgoing
    // session (i.e., associated to a 'connect'
    // operation).

    bsl::shared_ptr<NegotiationUserData> d_negotiationUserData_sp;
    // The negotiation user data, if any, provided by
    // the caller (for the 'connect' operation); unused
    // for a 'listen' operation.  This is the user data
    // that will be passed to the
    // 'Negotiator::negotiate'.

    void* d_resultState_p;
    // The result state cookie, if any, provided by the
    // caller (for the 'connect' operation); unused for
    // a 'listen' operation.  This is the initial value
    // that will be set for the
    // 'InitialConnectionContext::resultState' passed to the
    // 'Negotiator::negotiate'.
};

// -----------------------
// class TCPSessionFactory
// -----------------------

bslma::ManagedPtr<bmqst::StatContext>
TCPSessionFactory::channelStatContextCreator(
    const bsl::shared_ptr<bmqio::Channel>&                  channel,
    const bsl::shared_ptr<bmqio::StatChannelFactoryHandle>& handle)
{
    int peerAddress = 0;
    channel->properties().load(&peerAddress, k_CHANNEL_PROPERTY_PEER_IP);

    ntsa::Ipv4Address   ipv4Address(static_cast<bsl::uint32_t>(peerAddress));
    ntsa::IpAddress     ipAddress(ipv4Address);
    bmqst::StatContext* parent =
        bmqio::ChannelUtil::isLocalHost(ipAddress)
            ? d_statController_p->localChannelsStatContext()
            : d_statController_p->remoteChannelsStatContext();
    BSLS_ASSERT_SAFE(parent);

    bsl::string endpoint =
        handle->options().is<bmqio::ConnectOptions>()
            ? handle->options().the<bmqio::ConnectOptions>().endpoint()
            : channel->peerUri();

    int localPort = 0;
    channel->properties().load(
        &localPort,
        TCPSessionFactory::k_CHANNEL_PROPERTY_LOCAL_PORT);

    bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK
    return d_ports.addChannelContext(parent,
                                     endpoint,
                                     static_cast<bsl::uint16_t>(localPort));
}

void TCPSessionFactory::handleInitialConnection(
    const bsl::shared_ptr<bmqio::Channel>&   channel,
    const bsl::shared_ptr<OperationContext>& context)
{
    // executed by one of the *IO* threads

    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS = 0,
    };

    BALL_LOG_INFO << d_name << ": allocating a channel with '" << channel.get()
                  << "' [" << d_nbActiveChannels << " active channels]";

    // Create a unique InitialConnectionContext for the channel, from
    // the OperationContext.  When we start reading incoming messages, this
    // shared_ptr will be bound to the callback function of the ntc reader.
    // Since `handleEvent()` is always called as a result of reading, and
    // `InitialConnectionCompleteCb` is always triggered at the end of
    // `handleEvent()`, its lifetime ends when `InitialConnectionCompleteCb`
    // finishes.

    bsl::shared_ptr<InitialConnectionContext> initialConnectionContext_sp =
        bsl::allocate_shared<InitialConnectionContext>(
            d_allocator_p,
            context->d_isIncoming,
            d_authenticator_p,
            d_negotiator_p,
            context->d_negotiationUserData_sp,
            context->d_resultState_p,
            channel,
            bdlf::BindUtil::bindS(
                d_allocator_p,
                &TCPSessionFactory::initialConnectionComplete,
                this,
                bdlf::PlaceHolders::_1,  // status
                bdlf::PlaceHolders::_2,  // errorDescription
                bdlf::PlaceHolders::_3,  // session
                bdlf::PlaceHolders::_4,  // channel
                context));

    // Register the context.  It will be removed in
    // 'initialConnectionComplete'.
    {
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);
        d_channelRegistry.addStarting(channel.get(),
                                      initialConnectionContext_sp);
    }

    // Register as observer of the channel to get the 'onClose'
    channel->onClose(
        bdlf::BindUtil::bindS(d_allocator_p,
                              &TCPSessionFactory::onClose,
                              this,
                              channel,
                              bdlf::PlaceHolders::_1 /* bmqio::Status */));

    initialConnectionContext_sp->handleInitialConnection();
}

void TCPSessionFactory::readCallback(const bmqio::Status& status,
                                     int*                 numNeeded,
                                     bdlbb::Blob*         blob,
                                     ChannelInfo*         channelInfo)
{
    // executed by one of the *IO* threads

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(
            status.category() == bmqio::StatusCategory::e_CANCELED)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        // There is nothing to do in the event of a 'e_CANCELED' event, so
        // simply return.

        return;  // RETURN
    }

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(
            status.category() == bmqio::StatusCategory::e_CONNECTION)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        // There is a slight difference in behavior between BTE and NTZ when
        // the peer shuts down the connection. BTE implicitly calls channel
        // close(), and vast majority of the time does not trigger a read
        // callback with CLOSED event (translated to a bmqio e_CONNECTION event
        // by bmqio::Channel); OTH, NTZ always trigger a CLOSED event, but
        // doesn't call close().  We explicitly call close() on the channel
        // here to preserve the same behavior in NTZ as BTE and prevent a
        // warning from being logged.

        channelInfo->d_channel_sp->close();
        return;  // RETURN
    }

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channelInfo->d_eventProcessor_p &&
                     "EventProcessor must be set at this point");

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!status)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BALL_LOG_ERROR << "#TCP_READ_ERROR "
                       << channelInfo->d_session_sp->description()
                       << ": ReadCallback error [status: " << status
                       << ", channel: '" << channelInfo->d_channel_sp.get()
                       << "']";

        // Nothing much we can do, close the channel
        channelInfo->d_channel_sp->close();
        return;  // RETURN
    }

    Reader reader(this, channelInfo);

    const int rc = bmqio::ChannelUtil::handleRead(reader, numNeeded, blob);

    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(rc != 0)) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;
        BALL_LOG_ERROR << "#TCP_READ_ERROR "
                       << channelInfo->d_session_sp->description()
                       << ": ReadCallback unrecoverable error "
                       << "[status: " << status << ", channel: '"
                       << channelInfo->d_channel_sp.get() << "']:\n"
                       << bmqu::BlobStartHexDumper(blob);

        // Nothing much we can do, close the channel
        channelInfo->d_channel_sp->close();
        return;  // RETURN
    }
}

void TCPSessionFactory::read(ChannelInfo*       channelInfo,
                             const bdlbb::Blob& source,
                             int                offset,
                             int                length)
{
    // executed by one of the *IO* threads

    const bsl::shared_ptr<bdlbb::Blob> readBlob = d_blobSpPool_p->getObject();

    bdlbb::BlobUtil::append(readBlob.get(), source, offset, length);

    BALL_LOG_TRACE << channelInfo->d_session_sp->description()
                   << ": ReadCallback got a blob\n"
                   << bmqu::BlobStartHexDumper(readBlob.get());

    // Not updating d_heartbeatMonitor until there is a valid event

    bmqp::Event event(readBlob, d_allocator_p);
    if (BSLS_PERFORMANCEHINT_PREDICT_UNLIKELY(!event.isValid())) {
        BSLS_PERFORMANCEHINT_UNLIKELY_HINT;

        BALL_LOG_ERROR << "#TCP_INVALID_PACKET "
                       << channelInfo->d_session_sp->description()
                       << ": Received an invalid packet:\n"
                       << bmqu::BlobStartHexDumper(readBlob.get());
        return;  // RETURN
    }

    if (channelInfo->d_monitor_mp->checkData(channelInfo->d_channel_sp.get(),
                                             event)) {
        if (event.isAuthenticationEvent()) {
            onAuthenticationEvent(event, channelInfo);
        }
        else {
            channelInfo->d_eventProcessor_p->processEvent(
                event,
                channelInfo->d_session_sp->clusterNode());
        }
    }
}

void TCPSessionFactory::initialConnectionComplete(
    int                                      statusCode,
    const bsl::string&                       errorDescription,
    const bsl::shared_ptr<Session>&          session,
    const bsl::shared_ptr<bmqio::Channel>&   channel,
    const bsl::shared_ptr<OperationContext>& operationContext)
{
    // executed by one of the *IO* threads or an *AUTHENTICATION* thread

    // This context is removed from the registry in this function, however, we
    // need to keep a shared pointer to InitialConnectionContext alive in this
    // scope.
    // In some code paths we call channel->close(), and erasing the last
    // reference to InitialConnectionContext would remove the last reference
    // of channel: channel->close() would then cause a segfault.
    // On success, the channel stays in the starting channels until it is
    // promoted, so that 'onClose' always finds it in the registry.
    bsl::shared_ptr<InitialConnectionContext> initialConnectionContext_sp;
    {
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);
        initialConnectionContext_sp = d_channelRegistry.findStarting(
            channel.get());
        BSLS_ASSERT_SAFE(initialConnectionContext_sp);
        if (statusCode != 0) {
            d_channelRegistry.removeStarting(channel.get());
        }
    }

    // Reset any authentication message stored in the authentication context
    if (initialConnectionContext_sp->authenticationContext()) {
        initialConnectionContext_sp->authenticationContext()
            ->resetAuthenticationMessage();
    }

    if (statusCode != 0) {
        // Failed to negotiate
        BALL_LOG_WARN << "#INITIAL_CONNECTION " << d_name
                      << ": failed to authenticate/negotiate a session "
                      << "[channel: '" << channel.get()
                      << "', status: " << statusCode << ", error: '"
                      << errorDescription << "']";

        bmqio::Status status(bmqio::StatusCategory::e_GENERIC_ERROR,
                             "initialconnectionError",
                             statusCode,
                             d_allocator_p);
        channel->close(status);

        bdlma::LocalSequentialAllocator<64> localAlloc(d_allocator_p);
        bmqu::MemOutStream                  logStream(&localAlloc);
        logStream << "[channel: '" << channel.get() << "]";
        logOpenSessionTime(logStream.str(), channel);
        return;  // RETURN
    }

    // Successful negotiation
    BSLS_ASSERT_SAFE(initialConnectionContext_sp->negotiationContext());

    BALL_LOG_INFO
        << d_name
        << ": successfully authenticated and negotiated a session [session: '"
        << session->description() << "', channel: '" << channel.get()
        << "', maxMissedHeartbeat: "
        << initialConnectionContext_sp->negotiationContext()
               ->maxMissedHeartbeats()
        << "]";

    // Session is established; keep a hold to it.

    // First, 'decorate' the session shared_ptr's destructor so that we can
    // get a notification upon its destruction.

    // We could have const_cast the supplied 'session', but the below release
    // would then have potential side-effect on the caller if it wanted to
    // still use the object after invoking the negotiation callback.
    bsl::shared_ptr<Session>                  tmpSession = session;
    bsl::pair<Session*, bslma::SharedPtrRep*> rawSession =
        tmpSession.release();
    bsl::shared_ptr<Session> monitoredSession(
        rawSession.first,
        bdlf::BindUtil::bind(&TCPSessionFactory::onSessionDestroyed,
                             this,
                             d_self.acquireWeak(),
                             bdlf::PlaceHolders::_1,  // ptr
                             rawSession.second));     // rep

    ChannelInfoSp info;
    bool          isChannelClosed = false;

    {
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

        ++d_nbSessions;

        if (isClientOrProxy(session.get())) {
            ++d_nbOpenClients;
        }

        // check if the channel is not closed (we can be in authentication
        // thread while the channel is closed in IO thread)
        if (initialConnectionContext_sp->isClosed()) {
            BALL_LOG_WARN
                << "#TCP_UNEXPECTED_STATE " << d_name
                << ": got an already closed channel after negotiation.";

            d_channelRegistry.removeStarting(channel.get());
            isChannelClosed = true;
        }
        else {
            info = bsl::allocate_shared<ChannelInfo>(
                d_allocator_p,
                channel,
                initialConnectionContext_sp->authenticationContext(),
                initialConnectionContext_sp->authenticationClient(),
                monitoredSession,
                initialConnectionContext_sp->negotiationContext()
                    ->eventProcessor(),
                initialConnectionContext_sp->negotiationContext()
                    ->maxMissedHeartbeats(),
                d_initialMissedHeartbeatCounter);
            // See comments in 'calculateInitialMissedHbCounter'.

            d_channelRegistry.promote(channel.get(), info);

            if (info->d_monitor_mp->isHearbeatEnabled() &&
                d_heartbeatSchedulerActive) {
                // Enable/Disable heartbeating under the lock
                // If the 'result' below is 'false' and the channel gets
                // closed, then 'onClose' must be called and since the channel
                // is established, 'onClose' will disable heartbeat.
                d_scheduler_p->scheduleEvent(
                    bsls::SystemTime::nowMonotonicClock(),
                    bdlf::BindUtil::bind(&TCPSessionFactory::enableHeartbeat,
                                         this,
                                         info));
            }
        }
    }  // close mutex lock guard                                      // UNLOCK

    if (isChannelClosed) {
        // Since the 'session' has missed 'onClose', call 'tearDown' here.
        // 'd_mutex' must not be held here: 'tearDown' waits for the session
        // dispatcher thread, which may need 'd_mutex' to destroy a session.
        session->tearDown(session, false);
        return;  // RETURN
    }

    // Do not initiate reading from the channel.  Transport observer(s) will
    // enable the read when they are ready.

    bool result = false;

    if (d_isListening) {
        result = operationContext->d_resultCb(
            bmqio::ChannelFactoryEvent::e_CHANNEL_UP,
            bmqio::Status(),
            monitoredSession,
            initialConnectionContext_sp->negotiationContext()->cluster(),
            initialConnectionContext_sp->resultState(),
            bdlf::BindUtil::bind(&TCPSessionFactory::readCallback,
                                 this,
                                 bdlf::PlaceHolders::_1,  // status
                                 bdlf::PlaceHolders::_2,  // numNeeded
                                 bdlf::PlaceHolders::_3,  // blob
                                 info.get()));
    }

    if (!result) {
        // TODO: Revisit if still needed, following move to bmqio.
        //
        //       If 'stopListening' have been called, 'tearDown' may or may not
        //       have been called, depending whether the 'callback' has been
        //       called before or after 'stopListening'.  Invoke 'tearDown'
        //       explicitly (it supports subsequent calls).

        BALL_LOG_WARN << "#TCP_UNEXPECTED_STATE " << d_name << ":"
                      << (d_isListening ? " has encountered an error "
                                        : " has initiated shutdown ")
                      << "while negotiating a session [session: '"
                      << monitoredSession->description() << "', channel: '"
                      << channel.get() << "']";

        // This will eventually call 'btemt_ChannelPool::shutdown' which will
        // schedule channelStateCb/poolSessionStateCb/onClose/tearDown
        channel->close();

        logOpenSessionTime(session->description(), channel);
        return;  // RETURN
    }

    logOpenSessionTime(session->description(), channel);
}

void TCPSessionFactory::onSessionDestroyed(
    const bsl::weak_ptr<TCPSessionFactory>& self,
    void*                                   session,
    void*                                   sprep)
{
    // Delete the session object by releasing its associated rep.
    bslma::SharedPtrRep* rep = static_cast<bslma::SharedPtrRep*>(sprep);
    bool isClient            = isClientOrProxy(static_cast<Session*>(session));
    rep->releaseRef();

    bsl::shared_ptr<TCPSessionFactory> strongSelf = self.lock();
    if (!strongSelf) {
        // The TCPSessionFactory object was destroyed: this could happen
        // because in stop, we timeWait on all sessions to have been destroyed,
        // so if a session takes longer to be destroyed, this method could be
        // invoked after the factory has been deleted, in this case, nothing
        // more to do here.
        return;  // RETURN
    }

    bslmt::LockGuard<bslmt::Mutex> counterGuard(&d_mutex);  // LOCK

    if (isClient) {
        if (--d_nbOpenClients == 0) {
            d_noClientCondition.signal();
        }
    }

    if (--d_nbSessions == 0) {
        d_noSessionCondition.signal();
    }
}

void TCPSessionFactory::channelStateCallback(
    bmqio::ChannelFactoryEvent::Enum         event,
    const bmqio::Status&                     status,
    const bsl::shared_ptr<bmqio::Channel>&   channel,
    const bsl::shared_ptr<OperationContext>& context)
{
    // This function (over time) will be executed by each of the IO threads.
    // This is an infrequent enough operation (compared to a 'readCb') that it
    // is fine to do this here (since we have no other ways to
    // proactively-execute code in the IO threads created by the channelPool).
    setCurrentThreadNameOnce(d_threadName);

    BALL_LOG_TRACE << d_name << ": channelStateCallback [event: " << event
                   << ", status: " << status << ", channel: '" << channel.get()
                   << "', " << d_nbActiveChannels << " active channels]";

    switch (event) {
    case bmqio::ChannelFactoryEvent::e_CHANNEL_UP: {
        BSLS_ASSERT_SAFE(status);  // got a channel up, it must be success
        BSLS_ASSERT_SAFE(channel);

        if (!d_isListening) {
            BALL_LOG_INFO << "#SESSION_NEGOTIATION " << d_name
                          << ": has stopped listening and rejecting '"
                          << channel.get() << "'";

            bmqio::Status closeStatus(bmqio::StatusCategory::e_GENERIC_ERROR,
                                      d_allocator_p);
            channel->close(closeStatus);
        }
        else if (channel->peerUri().empty()) {
            BALL_LOG_ERROR << "#SESSION_NEGOTIATION " << d_name
                           << ": rejecting empty peer URI: '" << channel.get()
                           << "'";

            bmqio::Status closeStatus(bmqio::StatusCategory::e_GENERIC_ERROR,
                                      d_allocator_p);
            channel->close(closeStatus);
        }
        else {
            {  // Save begin session timestamp
               // TODO: it's possible to store this timestamp directly in one
               // of the bmqio::Channel implementations, so we don't need a
               // mutex synchronization for them at all.
                bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK
                d_timestampMap[channel.get()] =
                    bmqu::Time::highResolutionTimer();
            }  // close mutex lock guard // UNLOCK

            // Keep track of active channels, for logging purposes
            ++d_nbActiveChannels;

            handleInitialConnection(channel, context);
        }
    } break;
    case bmqio::ChannelFactoryEvent::e_CONNECT_ATTEMPT_FAILED: {
        // Nothing
    } break;
    case bmqio::ChannelFactoryEvent::e_CONNECT_FAILED: {
        // This means the session in 'listen' or 'connect' failed to
        // negotiate (maybe rejected by the remote peer..)
        context->d_resultCb(event,
                            status,
                            bsl::shared_ptr<Session>(),
                            0,  // Cluster*
                            context->d_resultState_p,
                            bmqio::Channel::ReadCallback());
    } break;
    default: {
        BSLS_ASSERT(false &&
                    "Unexpected ChannelFactorEvent; unreachable by design.");
        BSLA_UNREACHABLE;
    }
    }
}

void TCPSessionFactory::onClose(const bsl::shared_ptr<bmqio::Channel>& channel,
                                const bmqio::Status&                   status)
{
    // Executed by *ANY* thread

    --d_nbActiveChannels;

    BALL_LOG_INFO << d_name << ": onClose called for channel '"
                  << channel.get() << "', " << d_nbActiveChannels
                  << " active channels";

    int port = 0;
    channel->properties().load(
        &port,
        TCPSessionFactory::k_CHANNEL_PROPERTY_LOCAL_PORT);

    ChannelInfoSp channelInfo;
    {
        // Lookup the session and remove it from internal map
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

        // set the 'isClosed' flag under lock to be checked under lock in
        // 'initialConnectionComplete'.
        const bsl::shared_ptr<InitialConnectionContext>
            initialConnectionContext_sp = d_channelRegistry.findStarting(
                channel.get());
        if (initialConnectionContext_sp) {
            initialConnectionContext_sp->onClose();
        }

        channelInfo = d_channelRegistry.remove(channel.get());
        if (channelInfo) {
            // Synchronously remove from heartbeat monitored channels
            if (channelInfo->d_monitor_mp->isHearbeatEnabled() &&
                d_heartbeatSchedulerActive) {
                // NOTE: When shutting down, we don't care about heartbeat
                //       verifying the channel, therefore, as an optimization
                //       to avoid the one-by-one disable for each channel (as
                //       they all will get closed at this time), the 'stop()'
                //       sequence cancels the recurring event and wait before
                //       closing the channels, so we don't need to
                //       'disableHeartbeat' in this case.
                d_scheduler_p->scheduleEvent(
                    bsls::SystemTime::nowMonotonicClock(),
                    bdlf::BindUtil::bind(
                        bmqu::WeakMemFnUtil::weakMemFn(
                            &TCPSessionFactory::disableHeartbeat,
                            d_self.acquireWeak()),
                        channel.get()));
            }
        }

        d_ports.onDeleteChannelContext(port);
    }  // close mutex lock guard                                      // UNLOCK

    if (!channelInfo) {
        // We register to the close event as soon as the channel is up;
        // however, the channel is established only upon successful
        // negotiation; therefore a failed to negotiate channel (like during
        // intrusion testing) would trigger this trace.
        BALL_LOG_INFO << "#TCP_UNEXPECTED_STATE " << d_name
                      << ": onClose channel for an unknown channel '"
                      << channel.get() << "', " << d_nbActiveChannels
                      << " active channels, status: " << status;
    }
    else {
        BALL_LOG_INFO << d_name << ": onClose channel [session: '"
                      << channelInfo->d_session_sp->description()
                      << "', channel: '" << channel.get() << "', "
                      << d_nbActiveChannels << " active channels"
                      << ", status: " << status << "]";

        // Disable reauthentication timer if there's any
        if (channelInfo->d_authenticationCtx_sp) {
            channelInfo->d_authenticationCtx_sp->close();
        }

        if (channelInfo->d_authenticationClient_sp) {
            channelInfo->d_authenticationClient_sp->onClose();
        }

        // TearDown the session
        int isBrokerShutdown = false;
        if (status.category() == bmqio::StatusCategory::e_SUCCESS) {
            status.properties().load(&isBrokerShutdown,
                                     k_CHANNEL_STATUS_CLOSE_REASON);
        }
        channelInfo->d_session_sp->tearDown(channelInfo->d_session_sp,
                                            isBrokerShutdown);
    }
}

void TCPSessionFactory::onHeartbeatSchedulerEvent()
{
    // executed by the *SCHEDULER* thread

    for (ChannelMap::const_iterator it = d_heartbeatChannels.begin();
         it != d_heartbeatChannels.end();) {
        ChannelInfo* info = it->second.get();
        if (!info->d_monitor_mp->checkHeartbeat(info->d_channel_sp.get())) {
            const Session* session = info->d_session_sp.get();
            BSLS_ASSERT_SAFE(session);
            const ClusterNode* node = session->clusterNode();

            BALL_LOG_WARN << "#TCP_DEAD_CHANNEL " << d_name
                          << ": closing unresponsive channel after "
                          << info->d_monitor_mp->maxMissedHeartbeats()
                          << " missed heartbeats [session: '"
                          << session->description() << "', channel: '"
                          << info->d_channel_sp.get() << "', node: '"
                          << (node ? node->nodeDescription() : "") << "' ]";

            info->d_channel_sp->close();
            // Avoid interference with new connection on the channel
            it = d_heartbeatChannels.erase(it);
        }
        else {
            ++it;
        }
    }
}

void TCPSessionFactory::enableHeartbeat(
    const bsl::shared_ptr<ChannelInfo>& channelInfo_sp)
{
    // executed by the *SCHEDULER* thread

    BALL_LOG_INFO << d_name << ": enabling heartbeat for [session: '"
                  << channelInfo_sp->d_session_sp->description()
                  << "', channel: '" << channelInfo_sp->d_channel_sp.get()
                  << "' ]";

    d_heartbeatChannels[channelInfo_sp->d_channel_sp.get()] = channelInfo_sp;
}

void TCPSessionFactory::disableHeartbeat(const bmqio::Channel* channel_p)
{
    // executed by the *SCHEDULER* thread

    ChannelMap::const_iterator cit = d_heartbeatChannels.find(channel_p);

    if (cit == d_heartbeatChannels.end()) {
        // The `channel_p` have been removed as DEAD
        return;  // RETURN
    }
    const bsl::shared_ptr<ChannelInfo>& channelInfo_sp = cit->second;

    BSLS_ASSERT_SAFE(channelInfo_sp);
    BSLS_ASSERT_SAFE(channelInfo_sp->d_session_sp);

    BALL_LOG_INFO << d_name << ": disabling heartbeat for [session: '"
                  << channelInfo_sp->d_session_sp->description()
                  << "', channel: '" << channelInfo_sp->d_channel_sp.get()
                  << "' ]";

    d_heartbeatChannels.erase(cit);
}

void TCPSessionFactory::logOpenSessionTime(
    bsl::string_view                       sessionDescription,
    const bsl::shared_ptr<bmqio::Channel>& channel)
{
    bsls::Types::Int64 begin = 0;
    {
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

        TimestampMap::const_iterator it = d_timestampMap.find(channel.get());
        if (it != d_timestampMap.end()) {
            begin = it->second;
            d_timestampMap.erase(it);
        }

    }  // close mutex lock guard // UNLOCK

    if (begin) {
        BALL_LOG_INFO_BLOCK
        {
            const bsls::Types::Int64 elapsed =
                bmqu::Time::highResolutionTimer() - begin;
            BALL_LOG_OUTPUT_STREAM
                << "Open session '" << sessionDescription << "' for channel '"
                << channel.get()
                << "' took: " << bmqu::PrintUtil::prettyTimeInterval(elapsed)
                << " (" << elapsed << " nanoseconds)";
        }
    }
}

void TCPSessionFactory::stopHeartbeats()
{
    d_heartbeatChannels.clear();
}

int TCPSessionFactory::validateTcpInterfaces() const
{
    mqbcfg::TcpInterfaceConfigValidator validator;
    return validator(*d_config_mp);
}

void TCPSessionFactory::onAuthenticationEvent(
    const bmqp::Event& event,
    const ChannelInfo* channelInfo) const
{
    // executed by the *IO* thread

    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channelInfo);
    BSLS_ASSERT_SAFE(channelInfo->d_session_sp);

    const bsl::string_view description =
        channelInfo->d_session_sp->description();

    bmqp_ctrlmsg::AuthenticationMessage authenticationMessage;
    int rc = event.loadAuthenticationEvent(&authenticationMessage);
    if (rc != 0) {
        BALL_LOG_ERROR << "#CORRUPTED_EVENT " << description
                       << ": Received invalid authentication message "
                          "from client [reason: 'failed to decode', rc: "
                       << rc << "]:\n"
                       << bmqu::BlobStartHexDumper(event.blob());
        return;  // RETURN
    }

    BALL_LOG_INFO << description << ": Received an authentication message";

    if (authenticationMessage.isAuthenticationResponseValue()) {
        const bsl::shared_ptr<AuthenticationClient>& client =
            channelInfo->d_authenticationClient_sp;
        if (!client) {
            BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR " << description
                           << ": Dropping unsolicited AuthenticationResponse: "
                           << event;
            return;  // RETURN
        }

        bmqu::MemOutStream errorStream(d_allocator_p);
        rc = client->handleResponse(errorStream, authenticationMessage);
        if (rc != 0) {
            BALL_LOG_ERROR << "#AUTHENTICATION_FAILED " << description
                           << ": Reauthentication failed [reason: '"
                           << errorStream.str() << "', rc: " << rc << "]";

            bmqio::Status status(bmqio::StatusCategory::e_CANCELED,
                                 "reauthenticationError",
                                 rc,
                                 d_allocator_p);
            channelInfo->d_channel_sp->close(status);
        }

        return;  // RETURN
    }

    const bsl::shared_ptr<AuthenticationContext>& context =
        channelInfo->d_authenticationCtx_sp;
    if (!context) {
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR " << description
                       << ": Dropping AuthenticationRequest received on a "
                          "channel that was not authenticated: "
                       << event;
        return;  // RETURN
    }

    // Try to start reauthentication.  If another reauthentication is
    // in progress, drop this event.
    if (!context->tryStartReauthentication(
            authenticationMessage,
            event.authenticationEventEncodingType())) {
        BALL_LOG_ERROR << "#CLIENT_IMPROPER_BEHAVIOR " << description
                       << ": Dropping Authentication event since "
                          "authentication is in progress: "
                       << event;
        return;  // RETURN
    }

    bmqu::MemOutStream errorStream(d_allocator_p);
    rc = d_authenticator_p->handleReauthentication(errorStream,
                                                   context,
                                                   channelInfo->d_channel_sp);
    if (rc != 0) {
        bmqu::MemOutStream errStream(d_allocator_p);
        errStream << "#AUTHENTICATION_FAILED " << description
                  << ": Authentication failed [reason: '" << errorStream.str()
                  << "', rc: " << rc << "]";
        context->onReauthenticationError(channelInfo->d_channel_sp,
                                         rc,
                                         errStream.str());
        return;  // RETURN
    }
}

TCPSessionFactory::TCPSessionFactory(
    const mqbcfg::TcpInterfaceConfig& config,
    bdlmt::EventScheduler*            scheduler,
    bdlbb::BlobBufferFactory*         blobBufferFactory,
    bmqp::BlobPoolUtil::BlobSpPool*   blobSpPool,
    Authenticator*                    authenticator,
    Negotiator*                       negotiator,
    mqbstat::StatController*          statController,
    bslma::Allocator*                 allocator)
: d_self(this)  // use default allocator
, d_isStarted(false)
, d_config_mp(
      bslma::ManagedPtrUtil::allocateManaged<mqbcfg::TcpInterfaceConfig>(
          allocator,
          config))
, d_name("TCPSessionFactory '" + d_config_mp->name() + "'", allocator)
, d_scheduler_p(scheduler)
, d_blobBufferFactory_p(blobBufferFactory)
, d_blobSpPool_p(blobSpPool)
, d_authenticator_p(authenticator)
, d_negotiator_p(negotiator)
, d_statController_p(statController)
, d_resolutionContext_sp(
      bsl::allocate_shared<bmqex::SequentialContext>(allocator))
, d_channelFactoryPipeline_mp()
, d_threadName(allocator)
, d_nbActiveChannels(0)
, d_nbOpenClients(0)
, d_nbSessions(0)
, d_noSessionCondition(bsls::SystemClockType::e_MONOTONIC)
, d_noClientCondition(bsls::SystemClockType::e_MONOTONIC)
, d_channelRegistry(allocator)
, d_ports(allocator)
, d_heartbeatSchedulerActive(false)
, d_heartbeatChannels(allocator)
, d_initialMissedHeartbeatCounter(calculateInitialMissedHbCounter(config))
, d_listeningHandles(allocator)
, d_isListening(false)
, d_listenContexts(allocator)
, d_timestampMap(allocator)
, d_allocator_p(allocator)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(scheduler->clockType() ==
                     bsls::SystemClockType::e_MONOTONIC);
    BSLS_ASSERT_SAFE(d_blobSpPool_p);

    // Thread name
    d_threadName = "bmqIO_" + d_config_mp->name().substr(0, 15 - 6);
    // on Linux, a thread name is limited to 16 characters,
    // including the \0.
}

TCPSessionFactory::~TCPSessionFactory()
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(!d_isStarted &&
                    "stop() must be called before destroying this object");

    BALL_LOG_INFO << d_name << ": destructing";

    d_self.invalidate();
}

void TCPSessionFactory::cancelListeners()
{
    for (ListeningHandleMap::iterator it  = d_listeningHandles.begin(),
                                      end = d_listeningHandles.end();
         it != end;
         ++it) {
        BSLS_ASSERT_SAFE(it->second);
        it->second->cancel();
        it->second.reset();
    }

    d_listeningHandles.clear();
    d_listenContexts.clear();
}

int TCPSessionFactory::start(bsl::ostream& errorDescription)
{
    // PRECONDITIONS
    BSLS_ASSERT_OPT(!d_isStarted &&
                    "start() can only be called once on this object");

    enum RcEnum {
        // Value for the various RC error categories
        rc_SUCCESS                    = 0,
        rc_HOSTNAME_FAILURE           = -1,
        rc_IP_RESOLUTION_FAILURE      = -2,
        rc_INVALID_CONFIG             = -3,
        rc_RESOLUTION_CONTEXT_FAILURE = -4,
        rc_CHANNEL_FACTORY_FAILURE    = -5
    };

    BALL_LOG_INFO << d_name << ": starting";

    // Resolve the default address of this host
    bsl::string hostname;
    ntsa::Error error = bmqio::ResolveUtil::getHostname(&hostname);
    if (error.code() != ntsa::Error::e_OK) {
        errorDescription << d_name << ": failed to get local hostname "
                         << "[error: " << error << "]";
        return rc_HOSTNAME_FAILURE;  // RETURN
    }

    ntsa::Ipv4Address defaultIP;
    error = bmqio::ResolveUtil::getIpAddress(&defaultIP, hostname);
    if (error.code() != ntsa::Error::e_OK) {
        errorDescription << d_name << ": failed to get IP address of the host "
                         << "'" << hostname << "' [error: " << error << "]";
        return rc_IP_RESOLUTION_FAILURE;  // RETURN
    }

    BALL_LOG_INFO << d_name << " [Hostname: " << hostname
                  << ", ipAddress: " << defaultIP << "]";

    if (const int rc = validateTcpInterfaces()) {
        errorDescription << d_name << ": failed to validate the TCP interface "
                         << "config [rc: " << rc << "]";
        return (rc * 10) + rc_INVALID_CONFIG;  // RETURN
    }

    ntca::InterfaceConfig interfaceConfig = ntcCreateInterfaceConfig(
        *d_config_mp);

    bslmt::ThreadAttributes attributes;
    attributes.setThreadName("bmqDNSResolver");
    if (const int rc = d_resolutionContext_sp->start(attributes)) {
        errorDescription << d_name << ": failed to start the DNS resolution "
                         << "context [rc: " << rc << "]";
        return (rc * 10) + rc_RESOLUTION_CONTEXT_FAILURE;  // RETURN
    }

    bmqio::StatChannelFactoryConfig::StatContextCreatorFn statContextCreator(
        bdlf::BindUtil::bind(&TCPSessionFactory::channelStatContextCreator,
                             this,
                             bdlf::PlaceHolders::_1,  // channel
                             bdlf::PlaceHolders::_2)  // handle
    );

    typedef bmqio::ChannelFactoryPipeline::Config::ChannelFactoryBuilder
        ChannelFactoryBuilder;

    bsl::shared_ptr<bmqio::NtcChannelFactory> ntcChannelFactory =
        ChannelFactoryBuilders::ntcChannelFactory(d_allocator_p,
                                                  interfaceConfig,
                                                  d_blobBufferFactory_p);
    ChannelFactoryBuilder resolvingChannelFactoryBuilder =
        bdlf::BindUtil::bind(ChannelFactoryBuilders::resolvingChannelFactory,
                             d_allocator_p,
                             bdlf::PlaceHolders::_1,
                             d_resolutionContext_sp);
    ChannelFactoryBuilder reconnectingChannelFactoryBuilder =
        bdlf::BindUtil::bind(
            ChannelFactoryBuilders::reconnectingChannelFactory,
            d_allocator_p,
            bdlf::PlaceHolders::_1,
            d_scheduler_p);
    ChannelFactoryBuilder statChannelFactoryBuilder = bdlf::BindUtil::bind(
        ChannelFactoryBuilders::statChannelFactory,
        d_allocator_p,
        bdlf::PlaceHolders::_1,
        statContextCreator);

    {
        bmqio::ChannelFactoryPipeline::Config config(ntcChannelFactory,
                                                     d_allocator_p);
        config.addWith(resolvingChannelFactoryBuilder)
            .addWith(reconnectingChannelFactoryBuilder)
            .addWith(statChannelFactoryBuilder);
        bslma::ManagedPtr<bmqio::ChannelFactoryPipeline>
            channelFactoryPipeline_mp = bslma::ManagedPtrUtil::allocateManaged<
                bmqio::ChannelFactoryPipeline>(
                d_allocator_p,
                bslmf::MovableRefUtil::move(config));

        d_channelFactoryPipeline_mp = channelFactoryPipeline_mp;
    }

    if (const int rc = d_channelFactoryPipeline_mp->start()) {
        errorDescription << d_name << ": failed starting stat channel factory "
                         << "[rc: " << rc << "]";
        return (rc * 10) + rc_CHANNEL_FACTORY_FAILURE;  // RETURN
    }

    if (d_config_mp->heartbeatIntervalMs() != 0) {
        BALL_LOG_INFO
            << d_name << ": heartbeat enabled (interval: "
            << bmqu::PrintUtil::prettyTimeInterval(
                   d_config_mp->heartbeatIntervalMs() *
                   bdlt::TimeUnitRatio::k_NANOSECONDS_PER_MILLISECOND)
            << ")";

        bsls::TimeInterval interval;
        interval.addMilliseconds(d_config_mp->heartbeatIntervalMs());

        d_scheduler_p->scheduleRecurringEvent(
            &d_heartbeatSchedulerHandle,
            interval,
            bmqu::WeakMemFnUtil::weakMemFn(
                &TCPSessionFactory::onHeartbeatSchedulerEvent,
                d_self.acquireWeak()));
        d_heartbeatSchedulerActive = true;
    }
    else {
        BALL_LOG_INFO << d_name << ": heartbeat globally disabled by config";
    }

    BALL_LOG_INFO << d_name << ": successfully started";

    d_isStarted = true;

    return rc_SUCCESS;
}

int TCPSessionFactory::startListening(bsl::ostream&         errorDescription,
                                      const ResultCallback& resultCallback)
{
    BSLS_ASSERT_SAFE(d_isStarted && "TCPSessionFactory must be started first");

    // Adapt a legacy listener configuration
    if (d_config_mp->listeners().empty()) {
        mqbcfg::TcpInterfaceListener listener;
        listener.name() = d_config_mp->name();
        listener.port() = d_config_mp->port();
        int rc          = listen(listener, resultCallback);
        if (rc != 0) {
            errorDescription << d_name << ": failed listening to port '"
                             << d_config_mp->port() << "' [rc: " << rc << "]";
            cancelListeners();
            return rc;  // RETURN
        }
    }
    else {
        for (bsl::vector<mqbcfg::TcpInterfaceListener>::const_iterator
                 it  = d_config_mp->listeners().cbegin(),
                 end = d_config_mp->listeners().cend();
             it != end;
             ++it) {
            int rc = listen(*it, resultCallback);
            if (rc != 0) {
                errorDescription << d_name << ": failed listening to port '"
                                 << it->port() << "' [rc: " << rc << "]";
                cancelListeners();
                return rc;  // RETURN
            }
        }
    }

    d_isListening = true;
    return 0;
}

void TCPSessionFactory::stopListening()
{
    if (!d_isListening) {
        BALL_LOG_WARN << "#TCP_UNEXPECTED_STATE " << d_name
                      << " is not listening";
        return;  // RETURN
    }
    d_isListening = false;

    if (d_reconnectingChannelFactory_mp) {
        d_reconnectingChannelFactory_mp->disableReconnect();
    }

    cancelListeners();
}

void TCPSessionFactory::closeClients()
{
    bsl::vector<bsl::weak_ptr<Session> > clients(d_allocator_p);
    bool                                 timedOut = false;

    {
        bslmt::LockGuard<bslmt::Mutex> guard(&d_mutex);  // LOCK

        BALL_LOG_INFO << d_name << ": closing " << d_nbOpenClients
                      << " open client(s)";

        bmqio::Status     status(bmqio::StatusCategory::e_SUCCESS,
                             k_CHANNEL_STATUS_CLOSE_REASON,
                             true,
                             d_allocator_p);
        const ChannelMap& channels = d_channelRegistry.channels();
        for (ChannelMap::const_iterator it = channels.begin();
             it != channels.end();
             ++it) {
            if (isClientOrProxy(it->second->d_session_sp.get())) {
                // SDK client or proxy
                clients.push_back(it->second->d_session_sp);
                it->second->d_session_sp->channel()->close(status);
            }
        }

        // Wait for 'onClose' for all sessions.
        while (d_nbOpenClients) {
            bsls::TimeInterval timeout = bsls::SystemTime::nowMonotonicClock();
            timeout.addSeconds(k_CLIENT_CLOSE_WAIT);
            BALL_LOG_INFO << d_name << ": waiting up to "
                          << k_CLIENT_CLOSE_WAIT << "s for " << d_nbOpenClients
                          << " clients to close";
            const int rc = d_noClientCondition.timedWait(&d_mutex, timeout);
            if (rc == -1) {  // timeout
                break;       // BREAK
            }
        }

        if (d_nbOpenClients) {
            timedOut = true;
            BALL_LOG_ERROR << d_name
                           << ": timed out while waiting for clients to "
                           << "close, remaining clients: " << d_nbOpenClients;
        }
    }  // UNLOCK

    if (timedOut) {
        // Invalidate the remaining sessions before stopping all Dispatchers.
        // 'd_mutex' must not be held here: 'invalidate' waits for the session
        // dispatcher threads, which may need 'd_mutex' to destroy a session.

        for (size_t i = 0; i < clients.size(); ++i) {
            bsl::shared_ptr<Session> session = clients[i].lock();
            if (session) {
                BALL_LOG_ERROR << d_name << ": invalidating '"
                               << session->description() << "'";
                session->invalidate();
            }
        }
    }
}

void TCPSessionFactory::stop()
{
    if (!d_isStarted) {
        return;  // RETURN
    }
    d_isStarted = false;

    BALL_LOG_INFO << d_name << ": stopping [" << d_nbActiveChannels
                  << " active channels, " << d_nbSessions
                  << " alive sessions]";

    // NOTE: We don't need to manually call 'teardown' on any active session in
    //       the channel registry: calling 'stop' on the channel factory will
    //       invoke the 'onClose' for every sessions.

    // STOP
    d_resolutionContext_sp->stop();
    d_resolutionContext_sp->join();

    if (d_channelFactoryPipeline_mp) {
        d_channelFactoryPipeline_mp->stop();
    }

    // Wait for all sessions to have been destroyed
    d_mutex.lock();

    if (d_heartbeatSchedulerActive) {
        d_heartbeatSchedulerActive = false;

        // Cancel the scheduled heartbeat event
        d_scheduler_p->cancelEventAndWait(&d_heartbeatSchedulerHandle);

        d_scheduler_p->scheduleEvent(
            bsls::TimeInterval(0),
            bmqu::WeakMemFnUtil::weakMemFn(&TCPSessionFactory::stopHeartbeats,
                                           d_self.acquireWeak()));

        // No need to wait for 'stopHeartbeats' because 'd_heartbeatChannels'
        // keep counted reference to sessions ('ChannelInfo::d_session_sp') and
        // the code below waits for sessions destruction.
    }

    if (d_nbSessions != 0) {
        BALL_LOG_INFO << d_name << ": waiting up to " << k_SESSION_DESTROY_WAIT
                      << "s for " << d_nbSessions
                      << " sessions to be destroyed";
        while (d_nbSessions != 0) {
            bsls::TimeInterval timeout = bsls::SystemTime::nowMonotonicClock();
            timeout.addSeconds(k_SESSION_DESTROY_WAIT);
            const int rc = d_noSessionCondition.timedWait(&d_mutex, timeout);
            if (rc == -1) {  // timeout
                break;       // BREAK
            }
        }

        if (d_nbSessions != 0) {
            // We timed out
            BALL_LOG_ERROR << d_name
                           << ": timedout while waiting for sessions "
                           << "to be destroyed, remaining sessions: "
                           << d_nbSessions;
        }
    }
    d_mutex.unlock();

    // DESTROY
    d_channelFactoryPipeline_mp.reset();

    BALL_LOG_INFO << d_name << ": stopped";
}

int TCPSessionFactory::listen(const mqbcfg::TcpInterfaceListener& listener,
                              const ResultCallback& resultCallback)
{
    const int port = listener.port();

    BSLS_ASSERT_SAFE(d_listenContexts.find(port) == d_listenContexts.cend());
    BSLS_ASSERT_SAFE(d_listeningHandles.find(port) ==
                     d_listeningHandles.cend());

    // Maintain ownership of 'OperationContext' instead of passing it to
    // 'ChannelFactory::listen' because it may delete the context
    // (on stopListening) while operation (readCallback / negotiation) is in
    // progress.
    bsl::shared_ptr<OperationContext> context =
        bsl::allocate_shared<OperationContext>(d_allocator_p);
    d_listenContexts.emplace(port, context);

    context->d_resultCb      = resultCallback;
    context->d_isIncoming    = true;
    context->d_resultState_p = 0;

    bdlma::LocalSequentialAllocator<64> localAlloc(d_allocator_p);
    bmqu::MemOutStream                  endpoint(&localAlloc);
    endpoint << listener.address() << ":" << listener.port();
    bmqio::ListenOptions listenOptions;
    listenOptions.setEndpoint(endpoint.str());

    bslma::ManagedPtr<bmqio::ChannelFactory::OpHandle> listeningHandle_mp;
    bmqio::Status                                      status;
    d_channelFactoryPipeline_mp->listen(
        &status,
        &listeningHandle_mp,
        listenOptions,
        bdlf::BindUtil::bind(&TCPSessionFactory::channelStateCallback,
                             this,
                             bdlf::PlaceHolders::_1,  // event
                             bdlf::PlaceHolders::_2,  // status
                             bdlf::PlaceHolders::_3,  // channel
                             context));
    if (!status) {
        BALL_LOG_ERROR << "#TCP_LISTEN_FAILED " << d_name
                       << ": failed listening to '" << endpoint.str()
                       << "' [status: " << status << "]";
        d_isListening = false;
        return status.category();  // RETURN
    }

    BSLS_ASSERT_SAFE(listeningHandle_mp);

    OpHandleSp listeningHandle_sp(listeningHandle_mp, d_allocator_p);
    d_listeningHandles.emplace(port, listeningHandle_sp);

    BALL_LOG_INFO << d_name << ": successfully listening to '"
                  << endpoint.str() << "'";

    return 0;
}

int TCPSessionFactory::connect(
    bsl::string_view                            endpoint,
    const ResultCallback&                       resultCallback,
    const bsl::shared_ptr<NegotiationUserData>& negotiationUserData,
    void*                                       resultState,
    bool                                        shouldAutoReconnect)
{
    bsl::shared_ptr<OperationContext> context;
    context.createInplace(d_allocator_p);
    context->d_resultCb               = resultCallback;
    context->d_isIncoming             = false;
    context->d_resultState_p          = resultState;
    context->d_negotiationUserData_sp = negotiationUserData;

    bsl::string                         endpointStr(endpoint, d_allocator_p);
    bmqio::TCPEndpoint                  tcpEndpoint(endpointStr);
    bdlma::LocalSequentialAllocator<64> localAlloc(d_allocator_p);
    bmqu::MemOutStream                  endpointStream(&localAlloc);
    endpointStream << tcpEndpoint.host() << ":" << tcpEndpoint.port();

    bmqio::ConnectOptions options;
    options.setNumAttempts(bsl::numeric_limits<int>::max())
        .setAttemptInterval(bsls::TimeInterval(k_CONNECT_INTERVAL))
        .setEndpoint(endpointStream.str())
        .setAutoReconnect(shouldAutoReconnect);

    bmqio::Status status;
    d_channelFactoryPipeline_mp->connect(
        &status,
        0,  // no handle ..
        options,
        bdlf::BindUtil::bind(&TCPSessionFactory::channelStateCallback,
                             this,
                             bdlf::PlaceHolders::_1,  // event
                             bdlf::PlaceHolders::_2,  // status
                             bdlf::PlaceHolders::_3,  // channel
                             context));

    if (!status) {
        BALL_LOG_ERROR << "#TCP_CONNECT_FAILED " << d_name
                       << ": failed connecting to '" << endpointStream.str()
                       << "' [status: " << status << "]";
    }
    else {
        BALL_LOG_DEBUG << d_name << ": successfully initiated connection to '"
                       << endpointStream.str() << "'";
    }

    return status.category();
}

bool TCPSessionFactory::setNodeWriteQueueWatermarks(const Session& session)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(d_config_mp->nodeLowWatermark() > 0);
    BSLS_ASSERT_SAFE(d_config_mp->nodeLowWatermark() <=
                     d_config_mp->nodeHighWatermark());

    bsl::shared_ptr<bmqio::Channel> channel = session.channel();

    channel->setWriteQueueLowWatermark(d_config_mp->nodeLowWatermark());
    channel->setWriteQueueHighWatermark(d_config_mp->nodeHighWatermark());

    return true;
}

// ACCESSORS
bool TCPSessionFactory::isEndpointLoopback(bsl::string_view uri) const
{
    bsl::string        uriStr(uri, d_allocator_p);
    bmqio::TCPEndpoint endpoint(uriStr);

    if (!bmqio::ChannelUtil::isLocalHost(endpoint.host())) {
        return false;
    }

    // Use the original port specification method
    if (d_config_mp->listeners().empty()) {
        return endpoint.port() == d_config_mp->port();
    }

    PortMatcher portMatcher(endpoint.port());
    return bsl::any_of(d_config_mp->listeners().cbegin(),
                       d_config_mp->listeners().cend(),
                       portMatcher);
}

// ------------------------------------
// class TCPSessionFactory::ChannelInfo
// ------------------------------------

TCPSessionFactory::ChannelInfo::ChannelInfo(
    const bsl::shared_ptr<bmqio::Channel>&        channel_sp,
    const bsl::shared_ptr<AuthenticationContext>& authenticationContext,
    const bsl::shared_ptr<AuthenticationClient>&  authenticationClient,
    const bsl::shared_ptr<Session>&               monitoredSession,
    SessionEventProcessor*                        eventProcessor,
    int                                           maxMissedHeartbeats,
    int               initialMissedHeartbeatCounter,
    bslma::Allocator* allocator)
: d_channel_sp(channel_sp)
, d_authenticationCtx_sp(authenticationContext)
, d_authenticationClient_sp(authenticationClient)
, d_session_sp(monitoredSession)
, d_eventProcessor_p(eventProcessor)
, d_monitor_mp(bslma::ManagedPtrUtil::allocateManaged<bmqp::HeartbeatMonitor>(
      allocator,
      maxMissedHeartbeats,
      initialMissedHeartbeatCounter))
{
    if (!d_eventProcessor_p) {
        // No eventProcessor was provided default to the negotiated session
        d_eventProcessor_p = monitoredSession.get();
    }
}

// ----------------------------------------
// class TCPSessionFactory::ChannelRegistry
// ----------------------------------------

TCPSessionFactory::ChannelRegistry::ChannelRegistry(
    bslma::Allocator* allocator)
: d_startingChannels(allocator)
, d_channels(allocator)
{
}

void TCPSessionFactory::ChannelRegistry::addStarting(
    const bmqio::Channel*                            channel,
    const bsl::shared_ptr<InitialConnectionContext>& context)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);
    BSLS_ASSERT_SAFE(context);
    BSLS_ASSERT_SAFE(d_channels.find(channel) == d_channels.end());

    BSLA_MAYBE_UNUSED const bool inserted =
        d_startingChannels.emplace(channel, context).second;
    BSLS_ASSERT_SAFE(inserted);
}

void TCPSessionFactory::ChannelRegistry::removeStarting(
    const bmqio::Channel* channel)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);

    d_startingChannels.erase(channel);
}

void TCPSessionFactory::ChannelRegistry::promote(const bmqio::Channel* channel,
                                                 const ChannelInfoSp&  info)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);
    BSLS_ASSERT_SAFE(info);

    BSLA_MAYBE_UNUSED const bsl::size_t erased = d_startingChannels.erase(
        channel);
    BSLS_ASSERT_SAFE(erased == 1);

    BSLA_MAYBE_UNUSED const bool inserted =
        d_channels.emplace(channel, info).second;
    BSLS_ASSERT_SAFE(inserted);
}

TCPSessionFactory::ChannelInfoSp
TCPSessionFactory::ChannelRegistry::remove(const bmqio::Channel* channel)
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);

    ChannelMap::iterator it = d_channels.find(channel);
    if (it == d_channels.end()) {
        return ChannelInfoSp();  // RETURN
    }

    ChannelInfoSp info = it->second;
    d_channels.erase(it);
    return info;
}

bsl::shared_ptr<InitialConnectionContext>
TCPSessionFactory::ChannelRegistry::findStarting(
    const bmqio::Channel* channel) const
{
    // PRECONDITIONS
    BSLS_ASSERT_SAFE(channel);

    InitialConnectionContextMap::const_iterator it = d_startingChannels.find(
        channel);
    if (it == d_startingChannels.end()) {
        return bsl::shared_ptr<InitialConnectionContext>();  // RETURN
    }

    return it->second;
}

const TCPSessionFactory::ChannelMap&
TCPSessionFactory::ChannelRegistry::channels() const
{
    return d_channels;
}

// ------------------------------------
// class TCPSessionFactory::PortManager
// ------------------------------------

TCPSessionFactory::PortManager::PortManager(bslma::Allocator* allocator)
: d_portMap(allocator)
, d_allocator_p(allocator)
{
}

bslma::ManagedPtr<bmqst::StatContext>
TCPSessionFactory::PortManager::addChannelContext(bmqst::StatContext* parent,
                                                  const bsl::string&  endpoint,
                                                  bsl::uint16_t       port)
{
    bdlma::LocalSequentialAllocator<2048> localAllocator(d_allocator_p);
    bmqst::StatContextConfiguration statConfig(endpoint, &localAllocator);

    bslma::ManagedPtr<bmqst::StatContext> channelStatContext;

    PortMap::iterator portIt = d_portMap.find(port);

    if (portIt != d_portMap.end()) {
        channelStatContext = portIt->second.d_portContext->addSubcontext(
            statConfig);
        ++portIt->second.d_numChannels;
    }
    else {
        bmqst::StatContextConfiguration portConfig(
            static_cast<bsls::Types::Int64>(port),
            &localAllocator);
        bslma::ManagedPtr<bmqst::StatContext> portStatContext =
            parent->addSubcontext(
                portConfig.storeExpiredSubcontextValues(true));
        channelStatContext      = portStatContext->addSubcontext(statConfig);
        PortContext portContext = {portStatContext, 1};
        d_portMap.emplace(port, portContext);
    }

    return channelStatContext;
}

void TCPSessionFactory::PortManager::onDeleteChannelContext(bsl::uint16_t port)
{
    // Lookup the port's StatContext and remove it from the internal containers
    PortMap::iterator it = d_portMap.find(port);
    if (it != d_portMap.end() && --it->second.d_numChannels == 0) {
        d_portMap.erase(it);
    }
}

}  // close package namespace
}  // close enterprise namespace
