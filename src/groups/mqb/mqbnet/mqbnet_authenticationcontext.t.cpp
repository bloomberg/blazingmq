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

#include <mqbnet_authenticationcontext.h>

// BMQ
#include <bmqio_testchannel.h>
#include <bmqp_ctrlmsg_messages.h>
#include <bmqtst_scopedlogobserver.h>
#include <bmqu_memoutstream.h>
#include <bmqu_time.h>

// MQB
#include <mqbplug_authenticator.h>

// BDE
#include <ball_severity.h>
#include <bdlf_bind.h>
#include <bdlmt_eventscheduler.h>
#include <bsl_memory.h>
#include <bsl_optional.h>
#include <bsl_string.h>
#include <bsl_string_view.h>
#include <bslma_allocator.h>
#include <bslmt_threadutil.h>
#include <bsls_systemclocktype.h>
#include <bsls_timeinterval.h>
#include <bsls_types.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

struct TestClock {
    bdlmt::EventScheduler*              d_scheduler_p;
    bdlmt::EventSchedulerTestTimeSource d_timeSource;

    explicit TestClock(bdlmt::EventScheduler* scheduler,
                       bslma::Allocator*      allocator)
    : d_scheduler_p(scheduler)
    , d_timeSource(scheduler, allocator)
    {
        BSLS_ASSERT_OPT(scheduler);
    }

    bsls::TimeInterval realtimeClock() { return d_timeSource.now(); }
    bsls::TimeInterval monotonicClock() { return d_timeSource.now(); }
    bsls::Types::Int64 highResTimer()
    {
        return d_timeSource.now().totalNanoseconds();
    }
};

struct TestBench {
    bsl::shared_ptr<bmqio::TestChannel> d_channel;
    bdlmt::EventScheduler               d_scheduler;
    TestClock                           d_testClock;
    bslma::Allocator*                   d_allocator_p;

    TestBench(const TestBench&) BSLS_KEYWORD_DELETED;
    TestBench& operator=(const TestBench&) BSLS_KEYWORD_DELETED;

    explicit TestBench(bslma::Allocator* allocator)
    : d_channel(bsl::allocate_shared<bmqio::TestChannel>(allocator))
    , d_scheduler(bsls::SystemClockType::e_MONOTONIC, allocator)
    , d_testClock(&d_scheduler, allocator)
    , d_allocator_p(allocator)
    {
        bmqu::Time::shutdown();
        bmqu::Time::initialize(
            bdlf::BindUtil::bindS(allocator,
                                  &TestClock::realtimeClock,
                                  &d_testClock),
            bdlf::BindUtil::bindS(allocator,
                                  &TestClock::monotonicClock,
                                  &d_testClock),
            bdlf::BindUtil::bindS(allocator,
                                  &TestClock::highResTimer,
                                  &d_testClock),
            d_allocator_p);

        int rc = d_scheduler.start();
        BMQTST_ASSERT_EQ(rc, 0);
    }

    ~TestBench()
    {
        d_scheduler.cancelAllEventsAndWait();
        d_scheduler.stop();
    }

    bsl::shared_ptr<mqbnet::AuthenticationContext>
    createContext(mqbnet::AuthenticationState::Enum state =
                      mqbnet::AuthenticationState::e_AUTHENTICATING)
    {
        bmqp_ctrlmsg::AuthenticationMessage authnMsg;
        return bsl::allocate_shared<mqbnet::AuthenticationContext>(
            d_allocator_p,
            &d_scheduler,
            static_cast<mqbnet::InitialConnectionContext*>(0),
            "testMechanism",
            authnMsg,
            bmqp::EncodingType::e_BER,
            state);
    }
};

/// Authentication result for testing, with the principal it is created with
class TestAuthenticationResult : public mqbplug::AuthenticationResult {
  private:
    bsl::string                        d_principal;
    bsl::optional<bsls::Types::Uint64> d_lifetimeMs;

  public:
    TestAuthenticationResult(bsl::string_view  principal,
                             bslma::Allocator* allocator)
    : d_principal(principal, allocator)
    , d_lifetimeMs()
    {
    }

    bsl::string_view principal() const BSLS_KEYWORD_OVERRIDE
    {
        return d_principal;
    }

    const bsl::optional<bsls::Types::Uint64>&
    lifetimeMs() const BSLS_KEYWORD_OVERRIDE
    {
        return d_lifetimeMs;
    }
};

/// Alternately set the specified `first` and `second` results on the
/// specified `context`, the specified `count` times.
void alternateResults(
    mqbnet::AuthenticationContext*                        context,
    const bsl::shared_ptr<mqbplug::AuthenticationResult>& first,
    const bsl::shared_ptr<mqbplug::AuthenticationResult>& second,
    int                                                   count)
{
    for (int i = 0; i < count; ++i) {
        context->setAuthenticationResult(i % 2 ? second : first);
    }
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
// ------------------------------------------------------------------------
// BREATHING TEST
//
// Concerns:
//   - AuthenticationContext can be constructed in the AUTHENTICATING state,
//     transitioned to AUTHENTICATED, and subsequently closed.
//
// Plan:
//   1) Create a context in AUTHENTICATING state.
//   2) Call setAuthenticatedAndScheduleReauthn with no lifetime.
//   3) Verify it returns 0 (success).
//   4) Close the context.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    bmqu::MemOutStream                 errStream(alloc);
    bsl::optional<bsls::Types::Uint64> noLifetime;

    int rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     noLifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    ctx->close();
}

static void test2_zeroLifetimeTimeout()
// ------------------------------------------------------------------------
// ZERO LIFETIME TIMEOUT
//
// Concerns:
//   - When lifetime is 0, the timer fires immediately and the channel
//     is closed.
//
// Plan:
//   1) Create a context, authenticate with a lifetime of 0 ms.
//   2) Advance time by a minimal amount to trigger the scheduler.
//   3) Verify the channel was closed.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("ZERO LIFETIME TIMEOUT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    // Install log observer before anything else
    bmqtst::ScopedLogObserver logObserver(ball::Severity::e_ERROR, alloc);

    TestBench tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    const bsls::Types::Uint64          lifetimeMs = 0;
    bsl::optional<bsls::Types::Uint64> lifetime(lifetimeMs);

    bmqu::MemOutStream errStream(alloc);
    int                rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     lifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(1));

    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 1u);

    bmqio::TestChannel::CloseCall closeCall = tb.d_channel->popCloseCall();
    BMQTST_ASSERT_EQ(closeCall.d_status.category(),
                     bmqio::StatusCategory::e_CANCELED);

    BMQTST_ASSERT_EQ(logObserver.records().size(), 1u);
    BMQTST_ASSERT(bmqtst::ScopedLogObserverUtil::recordMessageMatch(
        logObserver.records()[0],
        ".*Reauthentication timeout.*",
        alloc));

    ctx->close();
}

static void test3_reauthenticationTimeout()
// ------------------------------------------------------------------------
// REAUTHENTICATION TIMEOUT
//
// Concerns:
//   - When a lifetime is specified during authentication, a timer is
//     scheduled.
//   - The channel is NOT closed before the lifetime expires.
//   - If no reauthentication is received before the timer fires, the
//     channel is closed.
//
// Plan:
//   1) Create a context, authenticate with a lifetime of 5000 ms.
//   2) Advance time in 1000 ms increments, verifying the channel is not
//      closed at each step before the lifetime expires.
//   3) Advance time to hit the lifetime boundary.
//   4) Verify the channel was closed and the error was logged.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("REAUTHENTICATION TIMEOUT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();

    // Install log observer before anything else
    bmqtst::ScopedLogObserver logObserver(ball::Severity::e_ERROR, alloc);

    TestBench tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    const bsls::Types::Uint64          lifetimeMs = 5000;
    const bsls::Types::Uint64          stepMs     = 1000;
    bsl::optional<bsls::Types::Uint64> lifetime(lifetimeMs);

    bmqu::MemOutStream errStream(alloc);
    int                rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     lifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);

    // 2) Advance in steps, channel must stay open before the lifetime
    for (bsls::Types::Uint64 elapsed = stepMs; elapsed < lifetimeMs;
         elapsed += stepMs) {
        PVV("Advancing to " << elapsed << " ms");
        tb.d_testClock.d_timeSource.advanceTime(
            bsls::TimeInterval().addMilliseconds(stepMs));
        BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);
    }

    // 3) Final step reaches the lifetime
    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(stepMs));

    // 4) Channel must now be closed
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 1u);

    bmqio::TestChannel::CloseCall closeCall = tb.d_channel->popCloseCall();
    BMQTST_ASSERT_EQ(closeCall.d_status.category(),
                     bmqio::StatusCategory::e_CANCELED);

    BMQTST_ASSERT_EQ(logObserver.records().size(), 1u);
    BMQTST_ASSERT(bmqtst::ScopedLogObserverUtil::recordMessageMatch(
        logObserver.records()[0],
        ".*Reauthentication timeout.*",
        alloc));

    ctx->close();
}

static void test4_reauthenticationBeforeTimeout()
// ------------------------------------------------------------------------
// REAUTHENTICATION BEFORE TIMEOUT
//
// Concerns:
//   - When a successful reauthentication occurs before the timer fires,
//     the old timer is cancelled and a new one is scheduled.
//   - The channel is not closed.
//
// Plan:
//   1) Create a context, authenticate with a lifetime of 5000 ms.
//   2) Advance time to 4000 ms (before timeout).
//   3) Verify channel was NOT closed.
//   4) Transition back to AUTHENTICATING via tryStartReauthentication().
//   5) Call setAuthenticatedAndScheduleReauthn again with a new lifetime.
//   6) Advance time another 5000 ms past the new schedule point.
//   7) Verify the channel was closed by the new timer.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("REAUTHENTICATION BEFORE TIMEOUT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    const bsls::Types::Uint64          lifetimeMs = 5000;
    bsl::optional<bsls::Types::Uint64> lifetime(lifetimeMs);

    bmqu::MemOutStream errStream(alloc);

    // 1) Initial authentication with lifetime
    int rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     lifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    // 2) Advance time to before the timeout
    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(4000));

    // 3) Channel should not have been closed
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);

    // 4) Simulate reauthentication starting
    bmqp_ctrlmsg::AuthenticationMessage authnMsg;
    const bool                          started =
        ctx->tryStartReauthentication(authnMsg, bmqp::EncodingType::e_BER);
    BMQTST_ASSERT(started);

    // 5) Reauthenticate with a new lifetime
    errStream.reset();
    const bsls::Types::Uint64          newLifetimeMs = 5000;
    bsl::optional<bsls::Types::Uint64> newLifetime(newLifetimeMs);

    rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                 newLifetime,
                                                 tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    // Old timer should have been cancelled, no close yet
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);

    // 6) Advance time past the new timer
    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(newLifetimeMs));

    // 7) Now the new timer fires and closes the channel
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 1u);

    ctx->close();
}

static void test5_noLifetimeNoTimer()
// ------------------------------------------------------------------------
// NO LIFETIME NO TIMER
//
// Concerns:
//   - When no lifetime is specified, no reauthentication timer is
//     scheduled and the channel is never closed by the context.
//
// Plan:
//   1) Create a context, authenticate without a lifetime.
//   2) Advance time significantly.
//   3) Verify the channel was NOT closed.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("NO LIFETIME NO TIMER");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    bmqu::MemOutStream                 errStream(alloc);
    bsl::optional<bsls::Types::Uint64> noLifetime;

    int rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     noLifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(100000));

    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);

    ctx->close();
}

static void test6_onCloseBeforeTimeout()
// ------------------------------------------------------------------------
// ON CLOSE BEFORE TIMEOUT
//
// Concerns:
//   - When onClose() is called before the reauthentication timer fires,
//     the timer is cancelled and the channel is not closed by the timeout
//     callback.
//   - Closing the channel is not the responsibility of the authentication
//     context when reauthentication is cancelled; the caller handles it.
//
// Plan:
//   1) Create a context, authenticate with a lifetime.
//   2) Call onClose() before the timer fires.
//   3) Advance time past the original lifetime.
//   4) Verify the channel was NOT closed.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("ON CLOSE BEFORE TIMEOUT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();

    const bsls::Types::Uint64          lifetimeMs = 5000;
    bsl::optional<bsls::Types::Uint64> lifetime(lifetimeMs);

    bmqu::MemOutStream errStream(alloc);
    int                rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     lifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);

    // 2) Close before timeout
    ctx->close();

    // 3) Advance time past the lifetime
    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(lifetimeMs));

    // 4) Channel should not have been closed
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);
}

static void test7_contextDestroyedBeforeTimeout()
// ------------------------------------------------------------------------
// CONTEXT DESTROYED BEFORE TIMEOUT
//
// Concerns:
//   - When the AuthenticationContext is destroyed before the
//     reauthentication timer fires, the WeakMemFn guard prevents the
//     callback from executing on the destroyed object.
//   - No crash or channel close occurs.
//
// Plan:
//   1) Create a context, authenticate with a lifetime.
//   2) Destroy the context.
//   3) Advance time past the lifetime.
//   4) Verify the channel was NOT closed.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CONTEXT DESTROYED BEFORE TIMEOUT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    {
        bsl::shared_ptr<mqbnet::AuthenticationContext> ctx =
            tb.createContext();

        const bsls::Types::Uint64          lifetimeMs = 5000;
        bsl::optional<bsls::Types::Uint64> lifetime(lifetimeMs);

        bmqu::MemOutStream errStream(alloc);
        int rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                         lifetime,
                                                         tb.d_channel);
        BMQTST_ASSERT_EQ(rc, 0);

        // 2) Context destroyed here
    }

    // 3) Advance time past the lifetime
    tb.d_testClock.d_timeSource.advanceTime(
        bsls::TimeInterval().addMilliseconds(10000));

    // 4) Channel should not have been closed
    BMQTST_ASSERT_EQ(tb.d_channel->numCloseCalls(), 0u);
}

static void test8_loadAuthenticationMessage()
// ------------------------------------------------------------------------
// LOAD AUTHENTICATION MESSAGE
//
// Concerns:
//   - loadAuthenticationMessage() succeeds only while AUTHENTICATING,
//     including during reauthentication.
//   - Once the context is closed (e.g., the client disconnected while an
//     authentication job was queued), it fails instead of asserting, and
//     leaves the outputs unmodified.
//
// Plan:
//   1) Create a context in AUTHENTICATING state and load the message.
//   2) Authenticate and verify that loading fails.
//   3) Start reauthentication and verify the new message is loaded.
//   4) Close the context and verify that loading fails.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("LOAD AUTHENTICATION MESSAGE");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bmqp_ctrlmsg::AuthenticationMessage initialMsg(alloc);
    initialMsg.makeAuthenticationRequest().mechanism() = "initial";

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx =
        bsl::allocate_shared<mqbnet::AuthenticationContext>(
            alloc,
            &tb.d_scheduler,
            static_cast<mqbnet::InitialConnectionContext*>(0),
            "testMechanism",
            initialMsg,
            bmqp::EncodingType::e_JSON,
            mqbnet::AuthenticationState::e_AUTHENTICATING);

    bmqp_ctrlmsg::AuthenticationMessage loadedMsg(alloc);
    bmqp::EncodingType::Enum loadedEncoding = bmqp::EncodingType::e_UNKNOWN;

    // 1) Initial authentication
    BMQTST_ASSERT(ctx->loadAuthenticationMessage(&loadedMsg, &loadedEncoding));
    BMQTST_ASSERT_EQ(loadedMsg, initialMsg);
    BMQTST_ASSERT_EQ(loadedEncoding, bmqp::EncodingType::e_JSON);

    // 2) Authenticated
    bmqu::MemOutStream                 errStream(alloc);
    bsl::optional<bsls::Types::Uint64> noLifetime;
    int rc = ctx->setAuthenticatedAndScheduleReauthn(errStream,
                                                     noLifetime,
                                                     tb.d_channel);
    BMQTST_ASSERT_EQ(rc, 0);
    BMQTST_ASSERT(
        !ctx->loadAuthenticationMessage(&loadedMsg, &loadedEncoding));

    // 3) Reauthentication
    bmqp_ctrlmsg::AuthenticationMessage reauthnMsg(alloc);
    reauthnMsg.makeAuthenticationRequest().mechanism() = "reauthn";
    BMQTST_ASSERT(
        ctx->tryStartReauthentication(reauthnMsg, bmqp::EncodingType::e_BER));
    BMQTST_ASSERT(ctx->loadAuthenticationMessage(&loadedMsg, &loadedEncoding));
    BMQTST_ASSERT_EQ(loadedMsg, reauthnMsg);
    BMQTST_ASSERT_EQ(loadedEncoding, bmqp::EncodingType::e_BER);

    // 4) Closed while AUTHENTICATING
    ctx->close();

    bmqp_ctrlmsg::AuthenticationMessage untouchedMsg(alloc);
    bmqp::EncodingType::Enum untouchedEncoding = bmqp::EncodingType::e_UNKNOWN;
    BMQTST_ASSERT(
        !ctx->loadAuthenticationMessage(&untouchedMsg, &untouchedEncoding));
    BMQTST_ASSERT(untouchedMsg.isUndefinedValue());
    BMQTST_ASSERT_EQ(untouchedEncoding, bmqp::EncodingType::e_UNKNOWN);
}

static void test9_authenticationResultReplacement()
// ------------------------------------------------------------------------
// AUTHENTICATION RESULT REPLACEMENT
//
// Concerns:
//   - `authenticationResult()` returns the latest result set.
//   - A result obtained before a replacement remains valid and unchanged.
//
// Plan:
//   Set a result, keep it, replace it, and check both.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("AUTHENTICATION RESULT REPLACEMENT");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();
    BMQTST_ASSERT(!ctx->authenticationResult());

    ctx->setAuthenticationResult(
        bsl::allocate_shared<TestAuthenticationResult>(alloc, "first", alloc));
    const bsl::shared_ptr<mqbplug::AuthenticationResult> kept =
        ctx->authenticationResult();
    BMQTST_ASSERT(kept);
    BMQTST_ASSERT_EQ(kept->principal(), "first");

    ctx->setAuthenticationResult(
        bsl::allocate_shared<TestAuthenticationResult>(alloc,
                                                       "second",
                                                       alloc));
    BMQTST_ASSERT_EQ(ctx->authenticationResult()->principal(), "second");
    BMQTST_ASSERT_EQ(kept->principal(), "first");

    ctx->close();
}

static void test10_concurrentResultAccess()
// ------------------------------------------------------------------------
// CONCURRENT RESULT ACCESS
//
// Concerns:
//   - The result can be read while another thread replaces it, as when a
//     session authorizes a request during reauthentication.
//
// Plan:
//   Replace the result repeatedly on one thread while reading it on
//   another, checking every read returns one of the results set.  Running
//   under ThreadSanitizer additionally verifies there is no data race.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CONCURRENT RESULT ACCESS");

    bslma::Allocator* alloc = bmqtst::TestHelperUtil::allocator();
    TestBench         tb(alloc);

    const int k_NUM_ITERATIONS = 20000;

    bsl::shared_ptr<mqbnet::AuthenticationContext> ctx = tb.createContext();
    const bsl::shared_ptr<mqbplug::AuthenticationResult> first =
        bsl::allocate_shared<TestAuthenticationResult>(alloc, "first", alloc);
    const bsl::shared_ptr<mqbplug::AuthenticationResult> second =
        bsl::allocate_shared<TestAuthenticationResult>(alloc, "second", alloc);
    ctx->setAuthenticationResult(first);

    bslmt::ThreadUtil::Handle writer;

    int rc = bslmt::ThreadUtil::createWithAllocator(
        &writer,
        bdlf::BindUtil::bindS(alloc,
                              &alternateResults,
                              ctx.get(),
                              first,
                              second,
                              k_NUM_ITERATIONS),
        alloc);
    BMQTST_ASSERT_EQ(rc, 0);

    for (int i = 0; i < k_NUM_ITERATIONS; ++i) {
        const bsl::shared_ptr<mqbplug::AuthenticationResult> result =
            ctx->authenticationResult();
        BMQTST_ASSERT(result == first || result == second);
    }

    bslmt::ThreadUtil::join(writer);
    ctx->close();
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    {
        bmqu::Time::initialize(bmqtst::TestHelperUtil::allocator());

        switch (_testCase) {
        case 0:
        case 10: test10_concurrentResultAccess(); break;
        case 9: test9_authenticationResultReplacement(); break;
        case 8: test8_loadAuthenticationMessage(); break;
        case 7: test7_contextDestroyedBeforeTimeout(); break;
        case 6: test6_onCloseBeforeTimeout(); break;
        case 5: test5_noLifetimeNoTimer(); break;
        case 4: test4_reauthenticationBeforeTimeout(); break;
        case 3: test3_reauthenticationTimeout(); break;
        case 2: test2_zeroLifetimeTimeout(); break;
        case 1: test1_breathingTest(); break;
        default: {
            cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << "\n";
            bmqtst::TestHelperUtil::testStatus() = -1;
        } break;
        }

        bmqu::Time::shutdown();
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}
