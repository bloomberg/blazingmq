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

#include <mqbauthz_policy.h>

// MQB
#include <mqbact_actions.h>
#include <mqbpoly_policies.h>

// BMQ
#include <bmqt_uri.h>

// BDE
#include <baljsn_decoder.h>
#include <baljsn_decoderoptions.h>
#include <bsl_optional.h>
#include <bsl_string.h>
#include <bsl_vector.h>
#include <bslma_bslallocator.h>
#include <bslma_managedptr.h>
#include <bslma_testallocatormonitor.h>
#include <bslma_usesbslmaallocator.h>
#include <bslmf_assert.h>

// TEST_DRIVER
#include <bmqtst_testhelper.h>
#include <gtest/gtest.h>

// CONVENIENCE
using namespace BloombergLP;

namespace {

class BaseTest : public ::testing::Test {
    bslma::TestAllocatorMonitor d_tam;

  protected:
    BaseTest()
    : d_tam(&bmqtst::TestHelperUtil::defaultAllocator())
    {
    }

    ~BaseTest() BSLS_KEYWORD_OVERRIDE { EXPECT_TRUE(d_tam.isInUseSame()); }
};

template <typename T>
int simpleDecode(T*                      obj,
                 bsl::string_view        encoded,
                 const bsl::allocator<>& alloc)
{
    bsl::istringstream     str(encoded);
    baljsn::Decoder        decoder(alloc.mechanism());
    baljsn::DecoderOptions decoderOptions;
    decoderOptions.setSkipUnknownElements(false);
    int rc = decoder.decode(str, obj, decoderOptions);
    if (rc != 0) {
        PVV_SAFE(decoder.loggedMessages());
    }
    return rc;
}

}

class TestPolicy_UriResource : public BaseTest {
  protected:
    ~TestPolicy_UriResource() BSLS_KEYWORD_OVERRIDE;

    struct TestCase {
        bsl::string_view d_uri;
        bool             d_shouldMatch;

        TestCase(bsl::string_view uri, bool shouldMatch)
        : d_uri(uri)
        , d_shouldMatch(shouldMatch)
        {
        }
    };
};

TestPolicy_UriResource::~TestPolicy_UriResource()
{
}

// Allocator-aware checks
BSLMF_ASSERT(bslma::UsesBslmaAllocator<mqbauthz::Policy_UriResource>::value);
BSLMF_ASSERT(
    bslma::UsesBslmaAllocator<mqbauthz::Policy_UriResourceDomain>::value);
BSLMF_ASSERT(
    bslma::UsesBslmaAllocator<mqbauthz::Policy_UriResourceQueue>::value);

TEST_F(TestPolicy_UriResource, defaultMatchesNone)
{
    bsl::allocator<>         alloc = bmqtst::TestHelperUtil::allocator();
    bsl::vector<bsl::string> testCases(alloc);
    testCases.emplace_back("bmq://bmq-test.uri-1/q123");
    testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
    testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

    mqbauthz::Policy_UriResource uriResource;

    bmqt::Uri uri(alloc.mechanism());
    for (bsl::vector<bsl::string>::const_iterator it  = testCases.cbegin(),
                                                  end = testCases.cend();
         it != end;
         ++it) {
        ASSERT_EQ(0, bmqt::UriParser::parse(&uri, NULL, *it));
        EXPECT_FALSE(uriResource.matches(uri));
    }
}

TEST_F(TestPolicy_UriResource, allowAllMatchesAll)
{
    bsl::allocator<>              alloc = bmqtst::TestHelperUtil::allocator();
    bsl::vector<bsl::string_view> testCases(alloc);
    testCases.emplace_back("bmq://bmq-test.uri-1/q123");
    testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
    testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

    mqbauthz::Policy_UriResource uriResource;
    ASSERT_EQ(0, mqbauthz::Policy_UriResource::parse(&uriResource, "*"));

    bmqt::Uri uri(alloc.mechanism());
    for (bsl::vector<bsl::string_view>::const_iterator it = testCases.cbegin(),
                                                       end = testCases.cend();
         it != end;
         ++it) {
        ASSERT_EQ(0, bmqt::UriParser::parse(&uri, NULL, *it));
        EXPECT_TRUE(uriResource.matches(uri));
    }
}

TEST_F(TestPolicy_UriResource, domainPatternMatchesAllQueuesInDomain)
{
    bsl::allocator<>      alloc = bmqtst::TestHelperUtil::allocator();
    bsl::vector<TestCase> testCases(alloc);
    testCases.emplace_back("bmq://bmq-test-uri-1/q123", true);
    testCases.emplace_back("bmq://bmq-test-uri-1.~pd/q123", true);
    testCases.emplace_back("bmq://bmq-test-uri-1.~pd/q123?id=myapp123", true);
    testCases.emplace_back("bmq://bmq-test-uri-2/q123", false);
    testCases.emplace_back("bmq://BMQ-TEST-URI-1/q123", false);

    mqbauthz::Policy_UriResource uriResource;
    ASSERT_EQ(0,
              mqbauthz::Policy_UriResource::parse(&uriResource,
                                                  "bmq-test-uri-1"));

    bmqt::Uri                                     uri(alloc.mechanism());
    typedef bsl::vector<TestCase>::const_iterator It;
    for (It it = bsl::cbegin(testCases), end = bsl::cend(testCases); it != end;
         ++it) {
        ASSERT_EQ(0, bmqt::UriParser::parse(&uri, NULL, it->d_uri));
        EXPECT_EQ(it->d_shouldMatch, uriResource.matches(uri));
    }
}

TEST_F(TestPolicy_UriResource, queuePatternMatchesQueue)
{
    bsl::allocator<>      alloc = bmqtst::TestHelperUtil::allocator();
    bsl::vector<TestCase> testCases(alloc);
    testCases.emplace_back("bmq://bmq-test-uri-1/q123", true);
    testCases.emplace_back("bmq://bmq-test-uri-1.~pd/q123", true);
    testCases.emplace_back("bmq://bmq-test-uri-1.~pd/q123?id=myapp123", true);
    testCases.emplace_back("bmq://bmq-test-uri-1/q456", false);
    testCases.emplace_back("bmq://bmq-test-uri-2/q123", false);
    testCases.emplace_back("bmq://BMQ-TEST-URI-1/q123", false);

    mqbauthz::Policy_UriResource uriResource;
    ASSERT_EQ(0,
              mqbauthz::Policy_UriResource::parse(&uriResource,
                                                  "bmq-test-uri-1/q123"));

    bmqt::Uri uri(alloc.mechanism());
    for (const TestCase *it  = bsl::cbegin(testCases),
                        *end = bsl::cend(testCases);
         it != end;
         ++it) {
        ASSERT_EQ(0, bmqt::UriParser::parse(&uri, NULL, it->d_uri));
        EXPECT_EQ(it->d_shouldMatch, uriResource.matches(uri));
    }
}

TEST_F(TestPolicy_UriResource, resourceSyntax)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();

    const bsl::string maxQueue(bmqt::Uri::k_QUEUENAME_MAX_LENGTH, 'q', alloc);
    const bsl::string longQueue(bmqt::Uri::k_QUEUENAME_MAX_LENGTH + 1,
                                'q',
                                alloc);

    bsl::vector<bsl::string> valid(alloc);
    valid.emplace_back("*");
    valid.emplace_back("bmq-test-domain");
    valid.emplace_back("bmq.test.domain.");
    valid.emplace_back("a-b_c.d/q-1_2.3");
    valid.emplace_back("bmq-test-domain/" + maxQueue);
    valid.emplace_back("bmq-test-domain/a..b");

    bsl::vector<bsl::string> invalid(alloc);
    invalid.emplace_back("");
    invalid.emplace_back("*.example.com");
    invalid.emplace_back("**");
    invalid.emplace_back("prod/");
    invalid.emplace_back("prod/*");
    invalid.emplace_back("prod domain/q");
    invalid.emplace_back("prod/q1,q2");
    invalid.emplace_back("prod/q/r");
    invalid.emplace_back("/q");
    invalid.emplace_back("dom.~dv");
    invalid.emplace_back("dom.~dv/q");
    invalid.emplace_back("a..b");
    invalid.emplace_back("a..b/q");
    invalid.emplace_back("prod\n");
    invalid.emplace_back("bmq-test-domain/" + longQueue);

    for (bsl::vector<bsl::string>::const_iterator it  = valid.cbegin(),
                                                  end = valid.cend();
         it != end;
         ++it) {
        mqbauthz::Policy_UriResource uriResource(alloc);
        EXPECT_EQ(0, mqbauthz::Policy_UriResource::parse(&uriResource, *it))
            << '"' << *it << '"';
    }

    for (bsl::vector<bsl::string>::const_iterator it  = invalid.cbegin(),
                                                  end = invalid.cend();
         it != end;
         ++it) {
        mqbauthz::Policy_UriResource uriResource(alloc);
        EXPECT_NE(0, mqbauthz::Policy_UriResource::parse(&uriResource, *it))
            << '"' << *it << '"';
    }
}

class TestPolicy_Permission : public BaseTest {
  protected:
    ~TestPolicy_Permission() BSLS_KEYWORD_OVERRIDE;

    bsl::allocator<> get_allocator() const
    {
        return bmqtst::TestHelperUtil::allocator();
    }

    int decodeRoleJson(mqbpoly::Role* role, bsl::string_view roleJson)
    {
        bsl::allocator<> alloc = get_allocator();
        return simpleDecode(role, roleJson, alloc);
    }
};

TestPolicy_Permission::~TestPolicy_Permission()
{
}

TEST_F(TestPolicy_Permission, emptyPermissionDenysAll)
{
    mqbauthz::Policy_Permission permission;

    EXPECT_FALSE(permission.isConnectClientAllowed());
    EXPECT_FALSE(permission.isConnectProxyAllowed());
    EXPECT_FALSE(permission.isConnectAdminAllowed());
    EXPECT_FALSE(permission.isConnectClusterNodeAllowed());

    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isQueueReadAllowed(*it));
            EXPECT_FALSE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, consumerClient)
{
    bsl::allocator<> alloc    = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson = "{"
                                "   \"id\": { \"name\": \"testUser\" },"
                                "   \"permissions\": ["
                                "       {"
                                "           \"action\": \"connectClient\""
                                "       },"
                                "       {"
                                "           \"action\": \"queueRead\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       }"
                                "   ]"
                                "}";
    mqbpoly::Role    role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    EXPECT_TRUE(permission.isConnectClientAllowed());
    EXPECT_FALSE(permission.isConnectProxyAllowed());
    EXPECT_FALSE(permission.isConnectAdminAllowed());
    EXPECT_FALSE(permission.isConnectClusterNodeAllowed());

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isQueueReadAllowed(*it));
            EXPECT_FALSE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, producerClient)
{
    bsl::allocator<> alloc    = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson = "{"
                                "   \"id\": { \"name\": \"testUser\" },"
                                "   \"permissions\": ["
                                "       {"
                                "           \"action\": \"connectClient\""
                                "       },"
                                "       {"
                                "           \"action\": \"queueWrite\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       }"
                                "   ]"
                                "}";
    mqbpoly::Role    role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    EXPECT_TRUE(permission.isConnectClientAllowed());
    EXPECT_FALSE(permission.isConnectProxyAllowed());
    EXPECT_FALSE(permission.isConnectAdminAllowed());
    EXPECT_FALSE(permission.isConnectClusterNodeAllowed());

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isQueueReadAllowed(*it));
            EXPECT_TRUE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, adminClient)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson =
        "{"
        "   \"id\": { \"name\": \"testUser\" },"
        "   \"permissions\": ["
        "       {"
        "           \"action\": \"connectAdmin\""
        "       },"
        "       {"
        "           \"action\": \"executeAdminCommand\""
        "       }"
        "   ]"
        "}";
    mqbpoly::Role role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    EXPECT_FALSE(permission.isConnectClientAllowed());
    EXPECT_FALSE(permission.isConnectProxyAllowed());
    EXPECT_TRUE(permission.isConnectAdminAllowed());
    EXPECT_FALSE(permission.isConnectClusterNodeAllowed());

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isQueueReadAllowed(*it));
            EXPECT_FALSE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, proxyBroker)
{
    bsl::allocator<> alloc    = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson = "{"
                                "   \"id\": { \"name\": \"testUser\" },"
                                "   \"permissions\": ["
                                "       {"
                                "           \"action\": \"connectProxy\""
                                "       },"
                                "       {"
                                "           \"action\": \"queueRead\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       },"
                                "       {"
                                "           \"action\": \"queueWrite\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       }"
                                "   ]"
                                "}";
    mqbpoly::Role    role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    EXPECT_FALSE(permission.isConnectClientAllowed());
    EXPECT_TRUE(permission.isConnectProxyAllowed());
    EXPECT_FALSE(permission.isConnectAdminAllowed());
    EXPECT_FALSE(permission.isConnectClusterNodeAllowed());

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isQueueReadAllowed(*it));
            EXPECT_TRUE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, clusterNode)
{
    bsl::allocator<> alloc    = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson = "{"
                                "   \"id\": { \"name\": \"testUser\" },"
                                "   \"permissions\": ["
                                "       {"
                                "           \"action\": \"connectClusterNode\""
                                "       },"
                                "       {"
                                "           \"action\": \"queueRead\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       },"
                                "       {"
                                "           \"action\": \"queueWrite\","
                                "           \"resources\": ["
                                "               { \"id\": \"*\" }"
                                "           ]"
                                "       }"
                                "   ]"
                                "}";
    mqbpoly::Role    role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    EXPECT_FALSE(permission.isConnectClientAllowed());
    EXPECT_FALSE(permission.isConnectProxyAllowed());
    EXPECT_FALSE(permission.isConnectAdminAllowed());
    EXPECT_TRUE(permission.isConnectClusterNodeAllowed());

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test.uri-1/q123");
        testCases.emplace_back("bmq://BMQ-TEST.URI-1/q123");
        testCases.emplace_back("bmq://bmq-test.uri-1.~pd/q123");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isQueueReadAllowed(*it));
            EXPECT_TRUE(permission.isQueueWriteAllowed(*it));
        }
    }

    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("HELP");
        testCases.emplace_back("DOMAINS DOMAIN foo");
        testCases.emplace_back("CONFIGPROVIDER CACHE_CLEAR ALL");
        testCases.emplace_back("CLUSTERS LIST");
        testCases.emplace_back("BROKERCONFIG DUMP");
        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isExecuteAdminCommandAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, queueAccessOnDomain)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson =
        "{"
        "   \"id\": { \"name\": \"testUser\" },"
        "   \"permissions\": ["
        "       {"
        "           \"action\": \"queueRead\","
        "           \"resources\": ["
        "               { \"id\": \"bmq-test-domain\" }"
        "           ]"
        "       },"
        "       {"
        "           \"action\": \"queueWrite\","
        "           \"resources\": ["
        "               { \"id\": \"bmq-test-domain\" }"
        "           ]"
        "       }"
        "   ]"
        "}";
    mqbpoly::Role role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    // Positive cases
    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test-domain/q123");
        testCases.emplace_back("bmq://bmq-test-domain/q456");
        testCases.emplace_back("bmq://bmq-test-domain/q123?id=foo");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isQueueReadAllowed(*it));
            EXPECT_TRUE(permission.isQueueWriteAllowed(*it));
        }
    }

    // Negative cases
    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://BMQ-TEST-DOMAIN/q123");
        testCases.emplace_back("bmq://bmq-test-domain-1/q123");
        testCases.emplace_back("bmq://b/q");
        testCases.emplace_back("");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isQueueReadAllowed(*it));
            EXPECT_FALSE(permission.isQueueWriteAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, queueAccessOnQueue)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson =
        "{"
        "   \"id\": { \"name\": \"testUser\" },"
        "   \"permissions\": ["
        "       {"
        "           \"action\": \"queueRead\","
        "           \"resources\": ["
        "               { \"id\": \"bmq-test-domain/test-queue\" }"
        "           ]"
        "       },"
        "       {"
        "           \"action\": \"queueWrite\","
        "           \"resources\": ["
        "               { \"id\": \"bmq-test-domain/test-queue\" }"
        "           ]"
        "       }"
        "   ]"
        "}";
    mqbpoly::Role role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    ASSERT_EQ(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));

    // Positive cases
    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test-domain/test-queue");
        testCases.emplace_back("bmq://bmq-test-domain/test-queue?id=foo");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_TRUE(permission.isQueueReadAllowed(*it));
            EXPECT_TRUE(permission.isQueueWriteAllowed(*it));
        }
    }

    // Negative cases
    {
        bsl::vector<bsl::string_view> testCases(alloc);
        testCases.emplace_back("bmq://bmq-test-domain/test-queue-1");
        testCases.emplace_back("bmq://bmq-test-domain/TEST-QUEUE");
        testCases.emplace_back("bmq://bmq-test-domain-2/test-queue");
        testCases.emplace_back("");

        for (bsl::vector<bsl::string_view>::const_iterator
                 it  = testCases.cbegin(),
                 end = testCases.cend();
             it != end;
             ++it) {
            EXPECT_FALSE(permission.isQueueReadAllowed(*it));
            EXPECT_FALSE(permission.isQueueWriteAllowed(*it));
        }
    }
}

TEST_F(TestPolicy_Permission, duplicateActionsFail)
{
    bsl::allocator<> alloc    = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson = "{"
                                "   \"id\": { \"name\": \"testUser\" },"
                                "   \"permissions\": ["
                                "       {"
                                "           \"action\": \"connectClient\""
                                "       },"
                                "       {"
                                "           \"action\": \"connectClient\""
                                "       }"
                                "   ]"
                                "}";
    mqbpoly::Role    role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    EXPECT_NE(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));
}

TEST_F(TestPolicy_Permission, invalidActionNameFails)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view roleJson =
        "{"
        "   \"id\": { \"name\": \"testUser\" },"
        "   \"permissions\": ["
        "       {"
        "           \"action\": \"immanentizeEschaton\""
        "       }"
        "   ]"
        "}";
    mqbpoly::Role role(alloc.mechanism());
    ASSERT_EQ(0, decodeRoleJson(&role, roleJson));

    mqbauthz::Policy_Permission permission;
    EXPECT_NE(0, mqbauthz::Policy_Permission::parse(&permission, role, alloc));
}

TEST_F(TestPolicy_Permission, invalidResourceFails)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();

    bsl::vector<bsl::string_view> testCases(alloc);
    testCases.emplace_back("{"
                           "   \"id\": { \"name\": \"testUser\" },"
                           "   \"permissions\": ["
                           "       {"
                           "           \"action\": \"queueRead\","
                           "           \"resources\": ["
                           "               { \"id\": \"\" },"
                           "               { \"id\": \"*\" }"
                           "           ]"
                           "       }"
                           "   ]"
                           "}");
    testCases.emplace_back("{"
                           "   \"id\": { \"name\": \"testUser\" },"
                           "   \"permissions\": ["
                           "       {"
                           "           \"action\": \"queueWrite\","
                           "           \"resources\": ["
                           "               { \"id\": \"*\" },"
                           "               { \"id\": \"/test-queue\" }"
                           "           ]"
                           "       }"
                           "   ]"
                           "}");

    for (bsl::vector<bsl::string_view>::const_iterator it = testCases.cbegin(),
                                                       end = testCases.cend();
         it != end;
         ++it) {
        mqbpoly::Role role(alloc.mechanism());
        ASSERT_EQ(0, decodeRoleJson(&role, *it));

        mqbauthz::Policy_Permission permission;
        EXPECT_NE(
            0,
            mqbauthz::Policy_Permission::parse(&permission, role, alloc));
    }
}

TEST_F(TestPolicy_Permission, resourcesOutliveRole)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();

    mqbauthz::Policy_Permission permission(alloc);
    {
        bsl::string_view roleJson =
            "{"
            "   \"id\": { \"name\": \"testUser\" },"
            "   \"permissions\": ["
            "       {"
            "           \"action\": \"queueRead\","
            "           \"resources\": ["
            "               { \"id\": \"bmq-test-domain-with-a-long-name\" }"
            "           ]"
            "       },"
            "       {"
            "           \"action\": \"queueWrite\","
            "           \"resources\": ["
            "               { \"id\": "
            "\"bmq-test-domain-with-a-long-name/test-queue-with-a-long-name\" "
            "}"
            "           ]"
            "       }"
            "   ]"
            "}";

        mqbpoly::Role role(alloc.mechanism());
        ASSERT_EQ(0, decodeRoleJson(&role, roleJson));
        ASSERT_EQ(
            0,
            mqbauthz::Policy_Permission::parse(&permission, role, alloc));
    }

    mqbauthz::Policy_Permission copy(permission, alloc);

    EXPECT_TRUE(copy.isQueueReadAllowed(
        "bmq://bmq-test-domain-with-a-long-name/any-queue"));
    EXPECT_FALSE(copy.isQueueReadAllowed("bmq://other-domain/any-queue"));
    EXPECT_TRUE(copy.isQueueWriteAllowed(
        "bmq://bmq-test-domain-with-a-long-name/test-queue-with-a-long-name"));
    EXPECT_FALSE(copy.isQueueWriteAllowed(
        "bmq://bmq-test-domain-with-a-long-name/other-queue"));
}

class TestPolicy : public BaseTest {
  protected:
    ~TestPolicy() BSLS_KEYWORD_OVERRIDE;

    bsl::allocator<> get_allocator() const
    {
        return bmqtst::TestHelperUtil::allocator();
    }

    int decodePolicyJson(mqbpoly::Policy* policy, bsl::string_view policyJson)
    {
        bsl::allocator<> alloc = get_allocator();
        return simpleDecode(policy, policyJson, alloc);
    }
};

TestPolicy::~TestPolicy()
{
}

TEST_F(TestPolicy, doctestPolicyDefinition)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view policyJson =
        "{"
        "    \"roles\": ["
        "        {"
        "            \"id\": { \"name\": \"anonymous\" },"
        "            \"permissions\": ["
        "                {"
        "                    \"action\": \"connectClient\""
        "                },"
        "                {"
        "                    \"action\": \"queueRead\","
        "                    \"resources\": ["
        "                        {"
        "                            \"id\": \"*\""
        "                        }"
        "                    ]"
        "                },"
        "                {"
        "                    \"action\": \"queueWrite\","
        "                    \"resources\": ["
        "                        {"
        "                            \"id\": \"*\""
        "                        }"
        "                    ]"
        "                }"
        "            ]"
        "        }"
        "    ]"
        "}";
    mqbpoly::Policy policyDef(alloc.mechanism());
    ASSERT_EQ(0, decodePolicyJson(&policyDef, policyJson));

    mqbauthz::Policy policy;
    EXPECT_EQ(0, mqbauthz::Policy::parse(&policy, policyDef, alloc));

    // Now check user "anonymous"'s permissions
    bsl::optional<const mqbauthz::Policy::Permission*> anonPermissionOpt =
        policy.get("anonymous");
    ASSERT_TRUE(anonPermissionOpt.has_value());
    ASSERT_TRUE(NULL != *anonPermissionOpt);

    const mqbauthz::Policy::Permission& anonPermission = **anonPermissionOpt;
    EXPECT_TRUE(anonPermission.isConnectClientAllowed());
    EXPECT_TRUE(!anonPermission.isConnectAdminAllowed());
    EXPECT_TRUE(
        anonPermission.isQueueReadAllowed("bmq://bmq-test-domain/test-queue"));
    EXPECT_TRUE(anonPermission.isQueueWriteAllowed(
        "bmq://bmq-test-domain/test-queue"));
    EXPECT_TRUE(!anonPermission.isExecuteAdminCommandAllowed("HELP"));
}

TEST_F(TestPolicy, noPermissions)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view policyJson =
        "{"
        "    \"roles\": ["
        "        {"
        "            \"id\": { \"name\": \"anonymous\" },"
        "            \"permissions\": []"
        "        }"
        "    ]"
        "}";
    mqbpoly::Policy policyDef(alloc.mechanism());
    ASSERT_EQ(0, decodePolicyJson(&policyDef, policyJson));

    mqbauthz::Policy policy;
    EXPECT_EQ(0, mqbauthz::Policy::parse(&policy, policyDef, alloc));

    // Now check user "anonymous"'s permissions
    bsl::optional<const mqbauthz::Policy::Permission*> anonPermissionOpt =
        policy.get("anonymous");
    ASSERT_TRUE(anonPermissionOpt.has_value());
    ASSERT_TRUE(NULL != *anonPermissionOpt);

    const mqbauthz::Policy::Permission& anonPermission = **anonPermissionOpt;
    EXPECT_FALSE(anonPermission.isConnectClientAllowed());
    EXPECT_FALSE(anonPermission.isConnectAdminAllowed());
    EXPECT_FALSE(
        anonPermission.isQueueReadAllowed("bmq://bmq-test-domain/test-queue"));
    EXPECT_FALSE(anonPermission.isQueueWriteAllowed(
        "bmq://bmq-test-domain/test-queue"));
    EXPECT_FALSE(anonPermission.isExecuteAdminCommandAllowed("HELP"));
}

TEST_F(TestPolicy, getNonExistantRole)
{
    bsl::allocator<> alloc      = bmqtst::TestHelperUtil::allocator();
    bsl::string_view policyJson = "{"
                                  "    \"roles\": []"
                                  "}";
    mqbpoly::Policy  policyDef(alloc.mechanism());
    ASSERT_EQ(0, decodePolicyJson(&policyDef, policyJson));

    mqbauthz::Policy policy;
    EXPECT_EQ(0, mqbauthz::Policy::parse(&policy, policyDef, alloc));

    // Now check user "anonymous"'s permissions
    bsl::optional<const mqbauthz::Policy::Permission*> anonPermissionOpt =
        policy.get("anonymous");
    ASSERT_FALSE(anonPermissionOpt.has_value());
}

TEST_F(TestPolicy, rolesMustBeUnique)
{
    bsl::allocator<> alloc = bmqtst::TestHelperUtil::allocator();
    bsl::string_view policyJson =
        "{"
        "    \"roles\": ["
        "        {"
        "            \"id\": { \"name\": \"anonymous\" },"
        "            \"permissions\": []"
        "        },"
        "        {"
        "            \"id\": { \"name\": \"anonymous\" },"
        "            \"permissions\": []"
        "        }"
        "    ]"
        "}";
    mqbpoly::Policy policyDef(alloc.mechanism());
    ASSERT_EQ(0, decodePolicyJson(&policyDef, policyJson));

    mqbauthz::Policy policy;
    EXPECT_NE(0, mqbauthz::Policy::parse(&policy, policyDef, alloc));
}

// ========================================================================
//                                  MAIN
// ------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    ::testing::InitGoogleTest(&argc, argv);

    bmqtst::TestHelperUtil::testStatus() = RUN_ALL_TESTS();

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}
