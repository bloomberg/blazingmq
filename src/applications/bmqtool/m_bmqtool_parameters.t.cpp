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

// bmqtool
#include <m_bmqtool_parameters.h>

// TEST DRIVER
#include <bmqtst_testhelper.h>

// BDE
#include <bsl_string.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace m_bmqtool;
using namespace bsl;

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_validateNumProcessingThreadsTest()
// ------------------------------------------------------------------------
// VALIDATE NUM PROCESSING THREADS TEST
//
// Concerns:
//   'validate' rejects fewer than one processing thread, in both the
//   session-event-handler and the no-session-event-handler mode: with an
//   event handler, the SDK requires a positive thread count; without one,
//   bmqtool polls the session with that many threads of its own, so zero
//   threads would never read an event.
//
// Plan:
//   Starting from the default parameters in interactive mode, set the
//   number of processing threads to zero, a negative value and a positive
//   value, with and without a session event handler, and check the result
//   of 'validate'.
//
// Testing:
//   validate
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("VALIDATE NUM PROCESSING THREADS TEST");

    const bool k_NO_SESSION_EVENT_HANDLER[] = {false, true};

    for (size_t i = 0; i < 2; ++i) {
        Parameters params(bmqtst::TestHelperUtil::allocator());
        params.setMode(ParametersMode::e_CLI)
            .setNoSessionEventHandler(k_NO_SESSION_EVENT_HANDLER[i]);

        bsl::string error(bmqtst::TestHelperUtil::allocator());

        params.setNumProcessingThreads(0);
        BMQTST_ASSERT(!params.validate(&error));
        BMQTST_ASSERT(!error.empty());

        params.setNumProcessingThreads(-1);
        BMQTST_ASSERT(!params.validate(&error));
        BMQTST_ASSERT(!error.empty());

        params.setNumProcessingThreads(1);
        BMQTST_ASSERT(params.validate(&error));
        BMQTST_ASSERT(error.empty());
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
    case 1: test1_validateNumProcessingThreadsTest(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << "\n";
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }

    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);

    // Check for default allocator is explicitly disabled as 'Parameters'
    // and 'Parameters::validate' may allocate temporaries with the default
    // allocator.
}
