// Copyright 2014-2025 Bloomberg Finance L.P.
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

#include <bmqt_sessionoptions.h>

#include <bmqu_memoutstream.h>

// BDE
#include <bdlb_chartype.h>
#include <bsl_algorithm.h>
#include <bsl_cstring.h>
#include <bsl_ios.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    // Create default sessionOptions
    bmqt::SessionOptions sessionOptions(bmqtst::TestHelperUtil::allocator());

    // Make sure 'k_BROKER_DEFAULT_PORT' and the default brokerUri are in sync
    {
        PV("CHECKING k_BROKER_DEFAULT_PORT and brokerUri()");
        bmqu::MemOutStream ss(bmqtst::TestHelperUtil::allocator());
        ss << "tcp://localhost:"
           << bmqt::SessionOptions::k_BROKER_DEFAULT_PORT;
        bsl::string str(ss.str().data(),
                        ss.str().length(),
                        bmqtst::TestHelperUtil::allocator());
        BMQTST_ASSERT_EQ(str, sessionOptions.brokerUri());
    }

    // Make sure the remaining default-value constants are in sync with the
    // values used by the default constructor.
    {
        PV("CHECKING remaining default-value constants");
        const int numProcessingThreads =
            bmqt::SessionOptions::k_NUM_PROCESSING_THREADS_DEFAULT;
        BMQTST_ASSERT_EQ(sessionOptions.numProcessingThreads(),
                         numProcessingThreads);

        const int blobBufferSize =
            bmqt::SessionOptions::k_BLOB_BUFFER_DEFAULT_SIZE;
        BMQTST_ASSERT_EQ(sessionOptions.blobBufferSize(), blobBufferSize);

        const bsls::Types::Int64 channelLowWatermark =
            bmqt::SessionOptions::k_CHANNEL_LOW_WATERMARK_DEFAULT;
        BMQTST_ASSERT_EQ(sessionOptions.channelLowWatermark(),
                         channelLowWatermark);

        const bsls::Types::Int64 channelHighWatermark =
            bmqt::SessionOptions::k_CHANNEL_HIGH_WATERMARK_DEFAULT;
        BMQTST_ASSERT_EQ(sessionOptions.channelHighWatermark(),
                         channelHighWatermark);

        const bsls::TimeInterval statsDumpInterval(
            bmqt::SessionOptions::k_STATS_DUMP_DEFAULT_INTERVAL_SEC);
        BMQTST_ASSERT_EQ(sessionOptions.statsDumpInterval(),
                         statsDumpInterval);

        const bsls::TimeInterval connectTimeout(
            bmqt::SessionOptions::k_CONNECT_DEFAULT_TIMEOUT_SEC);
        BMQTST_ASSERT_EQ(sessionOptions.connectTimeout(), connectTimeout);

        const bsls::TimeInterval disconnectTimeout(
            bmqt::SessionOptions::k_DISCONNECT_DEFAULT_TIMEOUT_SEC);
        BMQTST_ASSERT_EQ(sessionOptions.disconnectTimeout(),
                         disconnectTimeout);

        const int eventQueueLowWatermark =
            bmqt::SessionOptions::k_EVENT_QUEUE_LOW_WATERMARK_DEFAULT;
        BMQTST_ASSERT_EQ(sessionOptions.eventQueueLowWatermark(),
                         eventQueueLowWatermark);

        const int eventQueueHighWatermark =
            bmqt::SessionOptions::k_EVENT_QUEUE_HIGH_WATERMARK_DEFAULT;
        BMQTST_ASSERT_EQ(sessionOptions.eventQueueHighWatermark(),
                         eventQueueHighWatermark);
    }
}

static void test2_printTest()
{
    const char* const sampleSessionOptionsLayout =
        "[ brokerUri = \"tcp://localhost:30114\" processNameOverride = \"\" "
        "numProcessingThreads = 1 "
        "blobBufferSize = 4096 channelHighWatermark = 134217728 "
        "statsDumpInterval = 300 connectTimeout = 60 disconnectTimeout = 30 "
        "openQueueTimeout = 300 configureQueueTimeout = 300 "
        "closeQueueTimeout = 300 eventQueueLowWatermark = 50 "
        "eventQueueHighWatermark = 2000 hasAuthnCredentialCb = false "
        "hasHostHealthMonitor = false hasDistributedTracing = false "
        "userAgentPrefix = \"\" ]";
    bmqtst::TestHelper::printTestName("PRINT");
    PV("Testing print");
    bmqu::MemOutStream stream(bmqtst::TestHelperUtil::allocator());
    // Create default sessionOptions
    bmqt::SessionOptions sessionOptions(bmqtst::TestHelperUtil::allocator());
    stream << sessionOptions;
    BMQTST_ASSERT_EQ(stream.str(), sampleSessionOptionsLayout);
    stream.reset();
    PV("Bad stream test");
    stream << "NO LAYOUT";
    stream.clear(bsl::ios_base::badbit);
    stream << sessionOptions;
    BMQTST_ASSERT_EQ(stream.str(), "NO LAYOUT");
}

static void test3_setterGetterAndCopyTest()
{
    bmqtst::TestHelper::printTestName("SETTER GETTER");
    PVV("Setter getter test");
    // Create default sessionOptions
    bmqt::SessionOptions obj(bmqtst::TestHelperUtil::allocator());

    PVV("Checking setter and getter for brokerUri");
    const char* const brokerUri = "tcp://localhost:30115";
    BMQTST_ASSERT_NE(obj.brokerUri(), brokerUri);
    obj.setBrokerUri(brokerUri);
    BMQTST_ASSERT_EQ(obj.brokerUri(), brokerUri);

    PVV("Checking setter and getter for numProcessingThreads");
    const int numProcessingThreads = 2;
    BMQTST_ASSERT_NE(obj.numProcessingThreads(), numProcessingThreads);
    obj.setNumProcessingThreads(numProcessingThreads);
    BMQTST_ASSERT_EQ(obj.numProcessingThreads(), numProcessingThreads);

    PVV("Checking setter and getter for blobBufferSize");
    const int blobBufferSize = 8 * 1024;
    BMQTST_ASSERT_NE(obj.blobBufferSize(), blobBufferSize);
    obj.setBlobBufferSize(blobBufferSize);
    BMQTST_ASSERT_EQ(obj.blobBufferSize(), blobBufferSize);

    PVV("Checking setter and getter for channelHighWatermark");
    const bsls::Types::Int64 channelHighWatermark = 256 * 1024 * 1024;
    BMQTST_ASSERT_NE(obj.channelHighWatermark(), channelHighWatermark);
    obj.setChannelHighWatermark(channelHighWatermark);
    BMQTST_ASSERT_EQ(obj.channelHighWatermark(), channelHighWatermark);

    PVV("Checking setter and getter for statsDumpInterval");
    const bsls::TimeInterval statsDumpInterval(6 * 60.0);
    obj.setStatsDumpInterval(statsDumpInterval);
    BMQTST_ASSERT_EQ(obj.statsDumpInterval(), statsDumpInterval);

    PVV("Checking setter and getter for connectTimeout");
    const bsls::TimeInterval connectTimeout(70);
    BMQTST_ASSERT_NE(obj.connectTimeout(), connectTimeout);
    obj.setConnectTimeout(connectTimeout);
    BMQTST_ASSERT_EQ(obj.connectTimeout(), connectTimeout);

    PVV("Checking setter and getter for openQueueTimeout");
    const bsls::TimeInterval openQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 1);
    BMQTST_ASSERT_NE(obj.openQueueTimeout(), openQueueTimeout);
    obj.setOpenQueueTimeout(openQueueTimeout);
    BMQTST_ASSERT_EQ(obj.openQueueTimeout(), openQueueTimeout);

    PVV("Checking setter and getter for configureQueueTimeout");
    const bsls::TimeInterval configureQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 2);
    BMQTST_ASSERT_NE(obj.configureQueueTimeout(), configureQueueTimeout);
    obj.setConfigureQueueTimeout(configureQueueTimeout);
    BMQTST_ASSERT_EQ(obj.configureQueueTimeout(), configureQueueTimeout);

    PVV("Checking setter and getter for closeQueueTimeout");
    const bsls::TimeInterval closeQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 3);
    BMQTST_ASSERT_NE(obj.closeQueueTimeout(), closeQueueTimeout);
    obj.setCloseQueueTimeout(closeQueueTimeout);
    BMQTST_ASSERT_EQ(obj.closeQueueTimeout(), closeQueueTimeout);

    PVV("Checking setter and getter for eventQueueLowWatermark, "
        "eventQueueHighWatermark");
    const int eventQueueLowWatermark  = 51;
    const int eventQueueHighWatermark = 2001;
    BMQTST_ASSERT_NE(obj.eventQueueLowWatermark(), eventQueueLowWatermark);
    BMQTST_ASSERT_NE(obj.eventQueueHighWatermark(), eventQueueHighWatermark);
    obj.configureEventQueue(eventQueueLowWatermark, eventQueueHighWatermark);
    BMQTST_ASSERT_EQ(obj.eventQueueLowWatermark(), eventQueueLowWatermark);
    BMQTST_ASSERT_EQ(obj.eventQueueHighWatermark(), eventQueueHighWatermark);

    PVV("Checking setter and getter for userAgentPrefix");
    // 127 character long user agent with all printable characters.
    const char* const userAgentPrefix       = "0123456789"
                                              "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                              "abcdefghijklmnopqrstuvwxyz"
                                              "!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~"
                                              "                                 ";
    const bsl::size_t userAgentPrefixLength = bsl::strlen(userAgentPrefix);
    BMQTST_ASSERT_EQ(userAgentPrefixLength, 127u);
    BMQTST_ASSERT(bsl::all_of(userAgentPrefix,
                              userAgentPrefix + userAgentPrefixLength,
                              bdlb::CharType::isPrint));
    BMQTST_ASSERT_NE(obj.userAgentPrefix(), userAgentPrefix);
    obj.setUserAgentPrefix(userAgentPrefix);
    BMQTST_ASSERT_EQ(obj.userAgentPrefix(), userAgentPrefix);

    PVV("Copy constructor test");
    bmqt::SessionOptions objCopy(obj, bmqtst::TestHelperUtil::allocator());
    BMQTST_ASSERT_EQ(objCopy.brokerUri(), brokerUri);
    BMQTST_ASSERT_EQ(objCopy.numProcessingThreads(), numProcessingThreads);
    BMQTST_ASSERT_EQ(objCopy.blobBufferSize(), blobBufferSize);
    BMQTST_ASSERT_EQ(objCopy.channelHighWatermark(), channelHighWatermark);
    BMQTST_ASSERT_EQ(objCopy.statsDumpInterval(), statsDumpInterval);
    BMQTST_ASSERT_EQ(objCopy.connectTimeout(), connectTimeout);
    BMQTST_ASSERT_EQ(objCopy.openQueueTimeout(), openQueueTimeout);
    BMQTST_ASSERT_EQ(objCopy.configureQueueTimeout(), configureQueueTimeout);
    BMQTST_ASSERT_EQ(objCopy.closeQueueTimeout(), closeQueueTimeout);
    BMQTST_ASSERT_EQ(objCopy.eventQueueLowWatermark(), eventQueueLowWatermark);
    BMQTST_ASSERT_EQ(objCopy.eventQueueHighWatermark(),
                     eventQueueHighWatermark);
    BMQTST_ASSERT_EQ(objCopy.userAgentPrefix(), userAgentPrefix);
}

static void test4_copyAssignmentTest()
{
    bmqtst::TestHelper::printTestName("MOVE AND ASSIGNMENT");

    const char* const        brokerUri            = "tcp://localhost:30116";
    const char* const        processNameOverride  = "sessionoptions-test";
    const int                numProcessingThreads = 7;
    const int                blobBufferSize       = 16 * 1024;
    const bsls::Types::Int64 channelHighWatermark = 512 * 1024 * 1024;
    const bsls::TimeInterval statsDumpInterval(9 * 60.0);
    const bsls::TimeInterval connectTimeout(77);
    const bsls::TimeInterval disconnectTimeout(33);
    const bsls::TimeInterval openQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 10);
    const bsls::TimeInterval configureQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 11);
    const bsls::TimeInterval closeQueueTimeout(
        bmqt::SessionOptions::k_QUEUE_OPERATION_DEFAULT_TIMEOUT + 12);
    const int                eventQueueLowWatermark  = 71;
    const int                eventQueueHighWatermark = 3001;
    const char* const        userAgentPrefix         = "wrapper-lib/1.2.3";
    const bsls::TimeInterval channelWriteTimeout(8);

    bmqt::SessionOptions source(bmqtst::TestHelperUtil::allocator());
    source.setBrokerUri(brokerUri)
        .setProcessNameOverride(processNameOverride)
        .setNumProcessingThreads(numProcessingThreads)
        .setBlobBufferSize(blobBufferSize)
        .setChannelHighWatermark(channelHighWatermark)
        .setStatsDumpInterval(statsDumpInterval)
        .setConnectTimeout(connectTimeout)
        .setDisconnectTimeout(disconnectTimeout)
        .setOpenQueueTimeout(openQueueTimeout)
        .setConfigureQueueTimeout(configureQueueTimeout)
        .setCloseQueueTimeout(closeQueueTimeout)
        .configureEventQueue(eventQueueLowWatermark, eventQueueHighWatermark)
        .setUserAgentPrefix(userAgentPrefix)
        .setChannelWriteTimeout(channelWriteTimeout);

    PVV("Copy assignment");
    bmqt::SessionOptions copyAssigned(bmqtst::TestHelperUtil::allocator());
    copyAssigned = source;
    BMQTST_ASSERT_EQ(copyAssigned.brokerUri(), brokerUri);
    BMQTST_ASSERT_EQ(copyAssigned.processNameOverride(), processNameOverride);
    BMQTST_ASSERT_EQ(copyAssigned.numProcessingThreads(),
                     numProcessingThreads);
    BMQTST_ASSERT_EQ(copyAssigned.blobBufferSize(), blobBufferSize);
    BMQTST_ASSERT_EQ(copyAssigned.channelHighWatermark(),
                     channelHighWatermark);
    BMQTST_ASSERT_EQ(copyAssigned.statsDumpInterval(), statsDumpInterval);
    BMQTST_ASSERT_EQ(copyAssigned.connectTimeout(), connectTimeout);
    BMQTST_ASSERT_EQ(copyAssigned.disconnectTimeout(), disconnectTimeout);
    BMQTST_ASSERT_EQ(copyAssigned.openQueueTimeout(), openQueueTimeout);
    BMQTST_ASSERT_EQ(copyAssigned.configureQueueTimeout(),
                     configureQueueTimeout);
    BMQTST_ASSERT_EQ(copyAssigned.closeQueueTimeout(), closeQueueTimeout);
    BMQTST_ASSERT_EQ(copyAssigned.eventQueueLowWatermark(),
                     eventQueueLowWatermark);
    BMQTST_ASSERT_EQ(copyAssigned.eventQueueHighWatermark(),
                     eventQueueHighWatermark);
    BMQTST_ASSERT_EQ(copyAssigned.userAgentPrefix(), userAgentPrefix);
    BMQTST_ASSERT_EQ(copyAssigned.channelWriteTimeout(), channelWriteTimeout);
}

static void test5_channelWatermarkTest()
{
    bmqtst::TestHelper::printTestName("CHANNEL WATERMARK");

    const bsls::Types::Int64 k_MIN_HIGH_WATERMARK = 8 * 1024 * 1024;

    PVV("Checking setChannelWatermark preconditions and getters");
    {
        bmqt::SessionOptions obj(bmqtst::TestHelperUtil::allocator());

        // 'lowWatermark' must be >= 0
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelWatermark(-1, k_MIN_HIGH_WATERMARK + 1));

        // 'lowWatermark' must be < 'highWatermark'
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelWatermark(k_MIN_HIGH_WATERMARK + 1,
                                    k_MIN_HIGH_WATERMARK + 1));
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelWatermark(k_MIN_HIGH_WATERMARK + 2,
                                    k_MIN_HIGH_WATERMARK + 1));

        // 'highWatermark' must be > 8MB
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelWatermark(0, k_MIN_HIGH_WATERMARK));
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelWatermark(0, k_MIN_HIGH_WATERMARK - 1));

        // A valid combination passes and round-trips through the getters.
        const bsls::Types::Int64 lowWatermark  = 1 * 1024 * 1024;
        const bsls::Types::Int64 highWatermark = k_MIN_HIGH_WATERMARK + 1;
        BMQTST_ASSERT_OPT_PASS(
            obj.setChannelWatermark(lowWatermark, highWatermark));
        BMQTST_ASSERT_EQ(obj.channelLowWatermark(), lowWatermark);
        BMQTST_ASSERT_EQ(obj.channelHighWatermark(), highWatermark);
    }

    PVV("Checking setChannelHighWatermark preconditions");
    {
        bmqt::SessionOptions obj(bmqtst::TestHelperUtil::allocator());

        // 'value' must be > 8MB
        BMQTST_ASSERT_OPT_FAIL(
            obj.setChannelHighWatermark(k_MIN_HIGH_WATERMARK));

        // 'value' must be > the current low watermark
        const bsls::Types::Int64 lowWatermark = 9 * 1024 * 1024;
        obj.setChannelWatermark(lowWatermark, lowWatermark + 1024);
        BMQTST_ASSERT_OPT_FAIL(obj.setChannelHighWatermark(lowWatermark));
        BMQTST_ASSERT_OPT_PASS(
            obj.setChannelHighWatermark(lowWatermark + 1024 * 1024));
    }
}

static void test6_eventQueueWatermarkTest()
{
    bmqtst::TestHelper::printTestName("EVENT QUEUE WATERMARK");

    PVV("Checking configureEventQueue preconditions and getters");
    {
        bmqt::SessionOptions obj(bmqtst::TestHelperUtil::allocator());

        // 'lowWatermark' must be >= 0
        BMQTST_ASSERT_OPT_FAIL(obj.configureEventQueue(-1, 2000));

        // 'lowWatermark' must be < 'highWatermark'
        BMQTST_ASSERT_OPT_FAIL(obj.configureEventQueue(10, 10));
        BMQTST_ASSERT_OPT_FAIL(obj.configureEventQueue(11, 10));

        // The smallest valid combination passes and round-trips.
        BMQTST_ASSERT_OPT_PASS(obj.configureEventQueue(0, 1));
        BMQTST_ASSERT_EQ(obj.eventQueueLowWatermark(), 0);
        BMQTST_ASSERT_EQ(obj.eventQueueHighWatermark(), 1);

        // A typical combination passes and round-trips.
        BMQTST_ASSERT_OPT_PASS(obj.configureEventQueue(50, 2000));
        BMQTST_ASSERT_EQ(obj.eventQueueLowWatermark(), 50);
        BMQTST_ASSERT_EQ(obj.eventQueueHighWatermark(), 2000);
    }
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bmqtst::TestGuard guard(argc, argv);

    switch (guard.testCase()) {
    case 0:
    case 6: test6_eventQueueWatermarkTest(); break;
    case 5: test5_channelWatermarkTest(); break;
    case 4: test4_copyAssignmentTest(); break;
    case 3: test3_setterGetterAndCopyTest(); break;
    case 2: test2_printTest(); break;
    case 1: test1_breathingTest(); break;
    default: guard.caseNotFound(); break;
    }

    return guard.finish();
}
