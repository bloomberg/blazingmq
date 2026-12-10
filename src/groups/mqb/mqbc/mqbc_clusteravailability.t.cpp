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

// mqbc_clusteravailability.t.cpp -*-C++-*-
#include <mqbc_clusteravailability.h>

// BDE
#include <bdlf_bind.h>
#include <bdlf_placeholder.h>
#include <bsl_iostream.h>
#include <bsl_vector.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

using namespace BloombergLP;
using namespace BloombergLP::mqbc;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------

namespace {

/// CSL term of the last `setCsl`.
bsls::Types::Uint64 g_cslTerm = 1;

/// Records the calls of the `ClusterAvailability` callbacks.
struct Recorder {
    /// Partitions passed to `ActivateCb`, in call order.
    bsl::vector<int> d_activated;

    /// Number of `AvailableCb` calls.
    int d_numAvailable;

    Recorder()
    : d_activated(bmqtst::TestHelperUtil::allocator())
    , d_numAvailable(0)
    {
    }

    void onActivate(int partitionId) { d_activated.push_back(partitionId); }

    void onAvailable() { ++d_numAvailable; }

    void onActivationTimeout(BSLA_MAYBE_UNUSED int partitionId) {}

    /// Return `true` if no callback was called since the last check, and
    /// clear the record.
    bool isNone()
    {
        const bool result = d_activated.empty() && 0 == d_numAvailable;
        clear();
        return result;
    }

    /// Return `true` if, since the last check, `ActivateCb` was called only
    /// with the specified `partitionId`, and `AvailableCb` was called once
    /// if the specified `becomeAvailable` is `true`, and never otherwise.
    /// Clear the record.
    bool activates(int partitionId, bool becomeAvailable)
    {
        const bool result = 1 == d_activated.size() &&
                            partitionId == d_activated[0] &&
                            (becomeAvailable ? 1 : 0) == d_numAvailable;
        clear();
        return result;
    }

    void clear()
    {
        d_activated.clear();
        d_numAvailable = 0;
    }
};

/// Test object of `numPartitions` partitions, recording into a `Recorder`.
struct Tester {
    Recorder            d_recorder;
    ClusterAvailability d_obj;

    explicit Tester(int numPartitions)
    : d_recorder()
    , d_obj(numPartitions, bmqtst::TestHelperUtil::allocator())
    {
        d_obj.setCallbacks(bdlf::BindUtil::bind(&Recorder::onActivate,
                                                &d_recorder,
                                                bdlf::PlaceHolders::_1),
                           bdlf::BindUtil::bind(&Recorder::onAvailable,
                                                &d_recorder),
                           bdlf::BindUtil::bind(&Recorder::onActivationTimeout,
                                                &d_recorder,
                                                bdlf::PlaceHolders::_1));
    }
};

/// Report to the specified `obj` a CSL leader in a new CSL term.  If the
/// specified `isCaughtUp` is `true`, also report a `LeaderAdvisory` of that
/// term.
void setCsl(ClusterAvailability* obj, bool isCaughtUp)
{
    ++g_cslTerm;
    obj->onCslLeader(true, g_cslTerm);
    if (isCaughtUp) {
        obj->onLeaderAdvisoryApplied();
    }
}

}  // close unnamed namespace

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_breathingTest()
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");

    Tester               t(2);
    ClusterAvailability& obj = t.d_obj;
    Recorder&            rec = t.d_recorder;

    BMQTST_ASSERT(!obj.isActive(0));
    BMQTST_ASSERT(!obj.isCslCaughtUp());

    obj.onPartitionPrimary(1, 7, false);
    BMQTST_ASSERT(rec.isNone());
    BMQTST_ASSERT(!obj.isActive(1));

    obj.onPartitionNoPrimary(1);
    BMQTST_ASSERT(!obj.isActive(1));
}

static void test2_waitReasons()
{
    bmqtst::TestHelper::printTestName("WAIT REASONS");

    Tester               t(1);
    ClusterAvailability& obj = t.d_obj;
    Recorder&            rec = t.d_recorder;

    // No primary.
    setCsl(&obj, true);
    obj.setAppliedLeaseId(0, 5);
    obj.evaluate();
    BMQTST_ASSERT(rec.isNone());

    // CSL not caught up.
    setCsl(&obj, false);
    obj.onPartitionPrimary(0, 5, true);
    BMQTST_ASSERT(rec.isNone());

    // Self is the primary; sync point not applied.
    setCsl(&obj, true);
    obj.evaluate();
    BMQTST_ASSERT(rec.isNone());

    // The sync point of an earlier leaseId.
    obj.onSyncPointApplied(0, 4);
    BMQTST_ASSERT(rec.isNone());

    // The CSL leader stops.
    obj.onCslLeaderStopping();
    obj.onSyncPointApplied(0, 5);
    BMQTST_ASSERT(rec.isNone());

    // Both caught up.
    setCsl(&obj, true);
    obj.evaluate();
    BMQTST_ASSERT(rec.activates(0, true));
}

static void test3_selfPrimary()
{
    bmqtst::TestHelper::printTestName("SELF PRIMARY");

    Tester               t(1);
    ClusterAvailability& obj = t.d_obj;
    Recorder&            rec = t.d_recorder;

    setCsl(&obj, true);
    obj.setAppliedLeaseId(0, 5);
    obj.onPartitionPrimary(0, 5, true);
    BMQTST_ASSERT(rec.isNone());

    // The only partition becomes active: become available.
    obj.onSyncPointApplied(0, 5);
    BMQTST_ASSERT(rec.activates(0, true));
    BMQTST_ASSERT(obj.isActive(0));
    obj.evaluate();
    BMQTST_ASSERT(rec.isNone());

    // A new leaseId makes the partition not active; becoming active again
    // does not make self available again.
    obj.setAppliedLeaseId(0, 6);
    obj.onPartitionPrimary(0, 6, true);
    BMQTST_ASSERT(rec.isNone());
    BMQTST_ASSERT(!obj.isActive(0));
    obj.onSyncPointApplied(0, 6);
    BMQTST_ASSERT(rec.activates(0, false));
}

static void test4_syncPointAppliedFirst()
{
    bmqtst::TestHelper::printTestName("SYNC POINT APPLIED FIRST");

    // Self, as the primary, applies the sync point before the CSL state is
    // caught up.  The CSL event activates the partition.
    Tester               t(1);
    ClusterAvailability& obj = t.d_obj;
    Recorder&            rec = t.d_recorder;

    setCsl(&obj, false);
    obj.setAppliedLeaseId(0, 5);
    obj.onPartitionPrimary(0, 5, true);
    BMQTST_ASSERT(rec.isNone());
    obj.onSyncPointApplied(0, 5);
    BMQTST_ASSERT(rec.isNone());

    obj.onLeaderAdvisoryApplied();
    obj.evaluate();
    BMQTST_ASSERT(rec.activates(0, true));
    obj.evaluate();
    BMQTST_ASSERT(rec.isNone());
}

static void test5_otherRoles()
{
    bmqtst::TestHelper::printTestName("OTHER ROLES");

    {
        // Not the primary: the CSL state caught up activates the partition.
        Tester               t(1);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;
        setCsl(&obj, false);
        obj.setAppliedLeaseId(0, 5);
        obj.onPartitionPrimary(0, 5, false);
        BMQTST_ASSERT(rec.isNone());

        obj.onLeaderAdvisoryApplied();
        obj.evaluate();
        BMQTST_ASSERT(rec.activates(0, true));
    }
    {
        // Losing the primary makes the partition not active.
        Tester               t(1);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;
        setCsl(&obj, true);
        obj.setAppliedLeaseId(0, 5);
        obj.onPartitionPrimary(0, 5, false);
        BMQTST_ASSERT(rec.activates(0, true));

        obj.onPartitionNoPrimary(0);
        BMQTST_ASSERT(!obj.isActive(0));
        obj.evaluate();
        BMQTST_ASSERT(rec.isNone());
    }
    {
        // Losing the CSL leader leaves an active partition active.
        Tester               t(1);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;
        setCsl(&obj, true);
        obj.setAppliedLeaseId(0, 5);
        obj.onPartitionPrimary(0, 5, false);
        BMQTST_ASSERT(rec.activates(0, true));

        obj.onCslLeaderStopping();
        setCsl(&obj, false);
        BMQTST_ASSERT(obj.isActive(0));
    }
}

static void test6_cslEventSeveralPartitions()
{
    bmqtst::TestHelper::printTestName("CSL EVENT SEVERAL PARTITIONS");

    {
        // Self is the primary of partition 1, not of partition 0.  One CSL
        // event (a 'LeaderAdvisory' of the current term) activates partition
        // 0; partition 1 waits for the sync point.
        Tester               t(2);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;

        setCsl(&obj, false);
        obj.setAppliedLeaseId(0, 3);
        obj.setAppliedLeaseId(1, 4);
        obj.onPartitionPrimary(0, 3, false);
        obj.onPartitionPrimary(1, 4, true);
        BMQTST_ASSERT(rec.isNone());

        obj.onLeaderAdvisoryApplied();
        obj.evaluate();
        BMQTST_ASSERT(rec.activates(0, false));

        obj.onSyncPointApplied(1, 4);
        BMQTST_ASSERT(rec.activates(1, true));
    }
    {
        // Both partitions activated by one CSL event, then self available.
        Tester               t(2);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;

        setCsl(&obj, false);
        obj.setAppliedLeaseId(0, 3);
        obj.setAppliedLeaseId(1, 4);
        obj.onPartitionPrimary(0, 3, false);
        obj.onPartitionPrimary(1, 4, false);
        obj.onLeaderAdvisoryApplied();
        obj.evaluate();
        BMQTST_ASSERT_EQ(2U, rec.d_activated.size());
        BMQTST_ASSERT_EQ(0, rec.d_activated[0]);
        BMQTST_ASSERT_EQ(1, rec.d_activated[1]);
        BMQTST_ASSERT_EQ(1, rec.d_numAvailable);
    }
}

static void test7_cslCaughtUp()
{
    bmqtst::TestHelper::printTestName("CSL CAUGHT UP");

    Tester               t(1);
    ClusterAvailability& obj = t.d_obj;

    // A leader in term 3; no 'LeaderAdvisory' of term 3 applied.
    obj.onCslLeader(true, 3);
    BMQTST_ASSERT(!obj.isCslCaughtUp());

    // A 'LeaderAdvisory' of the current term.
    obj.onLeaderAdvisoryApplied();
    BMQTST_ASSERT(obj.isCslCaughtUp());

    // No leader, then the leader comes back in the same term.
    obj.onCslLeader(false, 3);
    BMQTST_ASSERT(!obj.isCslCaughtUp());
    obj.onCslLeader(true, 3);
    BMQTST_ASSERT(obj.isCslCaughtUp());

    // The leader stops.
    obj.onCslLeaderStopping();
    BMQTST_ASSERT(!obj.isCslCaughtUp());

    // A new term.
    obj.onCslLeader(true, 4);
    BMQTST_ASSERT(!obj.isCslCaughtUp());
}

static void test8_conversionToRemote()
{
    bmqtst::TestHelper::printTestName("CONVERSION TO REMOTE");

    // Self, the primary at leaseId 5, steps down.  The CSL state is caught
    // up, which would activate the partition at once.
    Tester               t(1);
    ClusterAvailability& obj = t.d_obj;
    Recorder&            rec = t.d_recorder;

    setCsl(&obj, true);
    obj.setAppliedLeaseId(0, 6);
    obj.onConversionToRemoteRequested(0, 6);
    obj.onPartitionPrimary(0, 6, false);
    BMQTST_ASSERT(rec.isNone());
    BMQTST_ASSERT(!obj.isActive(0));

    // A second stepdown before the first conversion is done: the first
    // conversion does not activate the partition.
    obj.setAppliedLeaseId(0, 8);
    obj.onConversionToRemoteRequested(0, 8);
    obj.onPartitionPrimary(0, 8, false);
    obj.onQueuesConvertedToRemote(0, 6);
    BMQTST_ASSERT(rec.isNone());
    BMQTST_ASSERT(!obj.isActive(0));

    // The last conversion activates the partition.
    obj.onQueuesConvertedToRemote(0, 8);
    BMQTST_ASSERT(rec.activates(0, true));
    BMQTST_ASSERT(obj.isActive(0));

    // A later primary does not wait for a conversion already done.
    obj.setAppliedLeaseId(0, 9);
    obj.onPartitionPrimary(0, 9, false);
    BMQTST_ASSERT(rec.activates(0, false));
}

static void test9_leaseIdApplied()
{
    bmqtst::TestHelper::printTestName("LEASEID APPLIED");

    {
        // Not the primary: the partition waits for self to apply the
        // primary's leaseId from the CSL.
        Tester               t(1);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;

        setCsl(&obj, true);
        obj.onPartitionPrimary(0, 5, false);
        BMQTST_ASSERT(rec.isNone());

        // A leaseId below the primary's does not activate the partition.
        obj.setAppliedLeaseId(0, 4);
        obj.evaluate();
        BMQTST_ASSERT(rec.isNone());
        BMQTST_ASSERT_EQ(4U, obj.appliedLeaseId(0));

        obj.setAppliedLeaseId(0, 5);
        obj.evaluate();
        BMQTST_ASSERT(rec.activates(0, true));

        // A leaseId applied from the CSL ahead of the partition leadership
        // event leaves the active partition active.
        obj.setAppliedLeaseId(0, 7);
        obj.evaluate();
        BMQTST_ASSERT(rec.isNone());
        BMQTST_ASSERT(obj.isActive(0));
        BMQTST_ASSERT_EQ(7U, obj.appliedLeaseId(0));

        // A lower leaseId is ignored.
        obj.setAppliedLeaseId(0, 6);
        BMQTST_ASSERT_EQ(7U, obj.appliedLeaseId(0));

        // A primary below the applied leaseId waits; the primary at the
        // applied leaseId activates the partition at once.
        obj.onPartitionPrimary(0, 6, false);
        BMQTST_ASSERT(rec.isNone());
        BMQTST_ASSERT(!obj.isActive(0));
        obj.onPartitionPrimary(0, 7, false);
        BMQTST_ASSERT(rec.activates(0, false));

        // 'setAppliedLeaseId' records without evaluating.
        obj.onPartitionPrimary(0, 8, false);
        BMQTST_ASSERT(rec.isNone());
        obj.setAppliedLeaseId(0, 8);
        BMQTST_ASSERT_EQ(8U, obj.appliedLeaseId(0));
        BMQTST_ASSERT(rec.isNone());
        obj.evaluate();
        BMQTST_ASSERT(rec.activates(0, false));
    }
    {
        // Self is the primary: the partition waits for both the sync point and
        // the applied leaseId, in either order.
        Tester               t(1);
        ClusterAvailability& obj = t.d_obj;
        Recorder&            rec = t.d_recorder;

        setCsl(&obj, true);
        obj.onPartitionPrimary(0, 5, true);
        obj.onSyncPointApplied(0, 5);
        BMQTST_ASSERT(rec.isNone());
        obj.setAppliedLeaseId(0, 5);
        obj.evaluate();
        BMQTST_ASSERT(rec.activates(0, true));

        obj.onPartitionPrimary(0, 6, true);
        obj.setAppliedLeaseId(0, 6);
        obj.evaluate();
        BMQTST_ASSERT(rec.isNone());
        obj.onSyncPointApplied(0, 6);
        BMQTST_ASSERT(rec.activates(0, false));
    }
    {
        // The leaseId of the last partition leadership event.
        Tester               t(2);
        ClusterAvailability& obj = t.d_obj;

        BMQTST_ASSERT_EQ(0U, obj.leaseId(1));
        obj.onPartitionPrimary(1, 3, false);
        BMQTST_ASSERT_EQ(3U, obj.leaseId(1));
        obj.onPartitionNoPrimary(1);
        BMQTST_ASSERT_EQ(3U, obj.leaseId(1));
    }
}

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    switch (_testCase) {
    case 0:
    case 9: test9_leaseIdApplied(); break;
    case 8: test8_conversionToRemote(); break;
    case 7: test7_cslCaughtUp(); break;
    case 6: test6_cslEventSeveralPartitions(); break;
    case 5: test5_otherRoles(); break;
    case 4: test4_syncPointAppliedFirst(); break;
    case 3: test3_selfPrimary(); break;
    case 2: test2_waitReasons(); break;
    case 1: test1_breathingTest(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << endl;
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}
