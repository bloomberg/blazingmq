// Copyright 2023 Bloomberg Finance L.P.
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

#include <mqbu_storagekey.h>

// MQB
#include <mqbs_filestoreprotocol.h>

#include <bmqc_orderedhashmap.h>
#include <bmqu_memoutstream.h>

// TEST DRIVER
#include <bmqtst_table.h>
#include <bmqtst_testhelper.h>

// BDE
#include <bdlb_random.h>
#include <bdlde_md5.h>
#include <bsl_set.h>
#include <bslh_hash.h>
#include <bsls_assert.h>
#include <bsls_keyword.h>
#include <bsls_timeutil.h>
#include <bsls_types.h>

#include <bsl_array.h>
#include <bsl_functional.h>
#include <bsl_limits.h>
#include <bsl_map.h>
#include <bsl_string_view.h>
#include <bsl_unordered_map.h>
#include <bsl_utility.h>
#include <bsl_vector.h>

// CONVENIENCE
using namespace BloombergLP;
using namespace bsl;

// ============================================================================
//                            TEST HELPERS UTILITY
// ----------------------------------------------------------------------------
namespace {

/// Populate the specified `key` buffer with a unique character array of
/// length `mqbu::StorageKey::e_KEY_LENGTH_BINARY` by hashing the specified
/// `value`, and also populate the specified `keys` with the result.
/// Behavior is undefined unless `key` and `keys` are not null and buffer
/// pointed by `key` is at least `mqbu::StorageKey::e_KEY_LENGTH_BINARY`
/// long.
void generateStorageKey(mqbu::StorageKey*                     key,
                        bsl::unordered_set<mqbu::StorageKey>* keys,
                        const bsl::string&                    value)
{
    bdlde::Md5::Md5Digest digest;
    bdlde::Md5            md5(value.data(), value.length());

    bsls::Types::Int64 time = bsls::TimeUtil::getTimer();
    md5.update(&time, sizeof(time));
    // NOTE: We add the time in the initial hash so that an open queue, close
    //       queue, open queue will yield a different hash, even for the same
    //       URI.
    md5.loadDigestAndReset(&digest);
    key->fromBinary(digest.buffer());

    while (keys->find(*key) != keys->end()) {
        // 'hashKey' already exists. Re-hash the hash, and append the current
        // time to the md5 input data (so that collisions won't potentially
        // degenerate to a long 'linkedList' like, since the hash of the hash
        // has a deterministic value).
        md5.update(digest.buffer(), mqbs::FileStoreProtocol::k_HASH_LENGTH);
        time = bsls::TimeUtil::getTimer();
        md5.update(&time, sizeof(time));
        md5.loadDigestAndReset(&digest);
        key->fromBinary(digest.buffer());
    }

    // Found a unique key
    keys->insert(*key);
}

/// @brief Replace the contents of the specified `keys` with unique random
///        `StorageKey`s.
///
/// @param[out] keys     The vector to fill.
/// @param      numKeys  The number of keys to generate.
void generateStorageKeys(bsl::vector<mqbu::StorageKey>* keys, size_t numKeys)
{
    BSLS_ASSERT_SAFE(keys);

    bsl::unordered_set<mqbu::StorageKey> uniqueKeys(
        bmqtst::TestHelperUtil::allocator());
    mqbu::StorageKey storageKey;
    bsl::string      uri("bmq://domain.subdomain.app/queue",
                    bmqtst::TestHelperUtil::allocator());

    keys->clear();
    keys->reserve(numKeys);
    for (size_t i = 0; i < numKeys; ++i) {
        generateStorageKey(&storageKey, &uniqueKeys, uri);
        keys->push_back(storageKey);
    }
}

// ============================================================================
//                                    TESTS
// ----------------------------------------------------------------------------

static void test1_StorageKeyHexUtil()
// ------------------------------------------------------------------------
//                       HEX/BINARY CONVERSIONS
// ------------------------------------------------------------------------
//
// Concerns:
//   Verify the correctness of binary to hex and hex to binary conversion.
//
// Testing: mqbu::StorageKeyHexUtil
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("HEX/BINARY CONVERSIONS");

    PV("hexToBinary");
    {
        struct Test {
            int                 d_line;
            const char*         d_hex;
            const unsigned char d_expected[8];
        } k_DATA[] = {
            {L_, "0000000000000000", {0, 0, 0, 0, 0, 0, 0, 0}},
            {L_, "FFFFFFFFFFFFFFFF", {255, 255, 255, 255, 255, 255, 255, 255}},
            {L_,
             "0011223344556677",
             {0x0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77}},
            {L_,
             "8899AABBCCDDEEFF",
             {0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF}},
            {L_,
             "0123456789ABCDEF",
             {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF}},
        };

        const size_t k_NUM_DATA = sizeof(k_DATA) / sizeof(*k_DATA);

        for (size_t idx = 0; idx < k_NUM_DATA; ++idx) {
            const Test& test = k_DATA[idx];

            PVV(test.d_line << ": converting '" << test.d_hex << "' to bin");
            char buffer[8] = {0};
            mqbu::StorageKeyHexUtil::hexToBinary(buffer, 8, test.d_hex);
            BMQTST_ASSERT_EQ_D("line " << test.d_line,
                               0,
                               bsl::memcmp(test.d_expected, buffer, 8));
        }
    }

    PV("binaryToHex");
    {
        struct Test {
            int                 d_line;
            const unsigned char d_binary[8];
            const char*         d_expected;
        } k_DATA[] = {
            {L_, {0, 0, 0, 0, 0, 0, 0, 0}, "0000000000000000"},
            {L_, {255, 255, 255, 255, 255, 255, 255, 255}, "FFFFFFFFFFFFFFFF"},
            {L_,
             {0x0, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
             "0011223344556677"},
            {L_,
             {0x88, 0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF},
             "8899AABBCCDDEEFF"},
            {L_,
             {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF},
             "0123456789ABCDEF"},
            {L_, {0x01, 0x02, 0x03}, "010203"},
        };

        const size_t k_NUM_DATA = sizeof(k_DATA) / sizeof(*k_DATA);

        for (size_t idx = 0; idx < k_NUM_DATA; ++idx) {
            const Test& test = k_DATA[idx];

            PVV(test.d_line << ": converting to hex (expected: "
                            << test.d_expected << ")");
            char   buffer[16] = {0};
            size_t l          = strlen(test.d_expected) / 2;
            mqbu::StorageKeyHexUtil::binaryToHex(
                buffer,
                reinterpret_cast<const char*>(test.d_binary),
                l);
            BMQTST_ASSERT_EQ_D("line " << test.d_line,
                               0,
                               bsl::memcmp(test.d_expected, buffer, l * 2));
        }
    }

    PV("Isomorphism");
    {
        const char k_HEX[]               = "0123456789ABCDEF";
        const char k_BINARY[]            = {4, 'a', '?', '1', 0, 22, 127, '*'};
        const int  k_SIZE                = 8;
        char       binaryToFill[k_SIZE]  = {0};
        char       hexToFill[2 * k_SIZE] = {0};

        PVV("binaryToHex(hexToBinary(x))");
        mqbu::StorageKeyHexUtil::hexToBinary(binaryToFill, k_SIZE, k_HEX);
        mqbu::StorageKeyHexUtil::binaryToHex(hexToFill, binaryToFill, k_SIZE);
        BMQTST_ASSERT_EQ(0, bsl::memcmp(k_HEX, hexToFill, k_SIZE * 2));

        PVV("hexToBinary(binaryToHex(x))");
        mqbu::StorageKeyHexUtil::binaryToHex(hexToFill, k_BINARY, k_SIZE);
        mqbu::StorageKeyHexUtil::hexToBinary(binaryToFill, k_SIZE, hexToFill);
        BMQTST_ASSERT_EQ(0, bsl::memcmp(k_BINARY, binaryToFill, k_SIZE));
    }
}

void test2_breathingTest()
// ------------------------------------------------------------------------
// BREATHING TEST
//
// Concerns:
//   Exercise the basic functionality of the component.
//
// Testing:
//   Basic functionality
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("BREATHING TEST");
    PV("Test some invalid StorageKeys");
    mqbu::StorageKey s1;
    BMQTST_ASSERT_EQ(true, s1.isNull());

    mqbu::StorageKey s2;
    s1 = s2;

    BMQTST_ASSERT_EQ(true, s1.isNull());
    BMQTST_ASSERT_EQ(true, s2.isNull());

    mqbu::StorageKey s3(s1);
    BMQTST_ASSERT_EQ(true, s3.isNull());

    PV("Create StorageKey s4 and s5 from valid hex");
    const char          k_VALID_HEX[] = "ABCDEF1234";
    const unsigned char k_VALID_BIN[] = {0xAB, 0xCD, 0xEF, 0x12, 0x34};
    mqbu::StorageKey    s4;
    s4.fromHex(k_VALID_HEX);
    BMQTST_ASSERT_EQ(false, s4.isNull());

    mqbu::StorageKey s5(mqbu::StorageKey::HexRepresentation(), k_VALID_HEX);
    BMQTST_ASSERT_EQ(false, s5.isNull());
    BMQTST_ASSERT_EQ(0,
                     bsl::memcmp(s4.data(),
                                 s5.data(),
                                 mqbu::StorageKey::e_KEY_LENGTH_BINARY));

    PV("Create StorageKey s6 and s7 from valid binary");
    const char       k_VALID_BINARY[] = "ABCDE";
    mqbu::StorageKey s6;
    s6.fromBinary(k_VALID_BINARY);
    BMQTST_ASSERT_EQ(false, s6.isNull());
    BMQTST_ASSERT_EQ(0,
                     bsl::memcmp(k_VALID_BINARY,
                                 s6.data(),
                                 mqbu::StorageKey::e_KEY_LENGTH_BINARY));
    BMQTST_ASSERT_EQ(
        s6,
        reinterpret_cast<const mqbu::StorageKey&>(k_VALID_BINARY));

    mqbu::StorageKey s7(mqbu::StorageKey::BinaryRepresentation(),
                        k_VALID_BINARY);
    BMQTST_ASSERT_EQ(false, s7.isNull());
    BMQTST_ASSERT_EQ(0,
                     bsl::memcmp(s6.data(),
                                 s7.data(),
                                 mqbu::StorageKey::e_KEY_LENGTH_BINARY));

    PV("Create StorageKey from integer");
    mqbu::StorageKey s8(0u);
    BMQTST_ASSERT_EQ(false, s8.isNull());

    mqbu::StorageKey s9(0u);
    BMQTST_ASSERT_EQ(false, s9.isNull());

    BMQTST_ASSERT_EQ(true, s8 == s9);
    BMQTST_ASSERT_EQ(false, s8 != s9);

    mqbu::StorageKey s10(bsl::numeric_limits<unsigned int>::max());
    BMQTST_ASSERT_EQ(false, s10.isNull());

    mqbu::StorageKey s11(bsl::numeric_limits<unsigned int>::max());
    BMQTST_ASSERT_EQ(false, s11.isNull());

    BMQTST_ASSERT_EQ(true, s10 == s11);
    BMQTST_ASSERT_EQ(false, s10 != s11);

    PV("Checking accessors");
    char s[mqbu::StorageKey::e_KEY_LENGTH_HEX];
    s5.loadHex(s);
    BMQTST_ASSERT_EQ(
        0,
        memcmp(k_VALID_HEX, s, mqbu::StorageKey::e_KEY_LENGTH_HEX));

    bsl::vector<char> binBuf(bmqtst::TestHelperUtil::allocator());
    s5.loadBinary(&binBuf);
    BMQTST_ASSERT_EQ(0,
                     memcmp(k_VALID_BIN,
                            &binBuf[0],
                            mqbu::StorageKey::e_KEY_LENGTH_BINARY));

    PV("Checking overloaded == and != operators");
    BMQTST_ASSERT_EQ(false, s4 == s6);
    BMQTST_ASSERT_EQ(true, s4 == s5);
    BMQTST_ASSERT_EQ(false, s4 != s5);
    BMQTST_ASSERT_EQ(true, s4 != s6);

    PV("Checking default hashing and less than operator");
    bsl::map<mqbu::StorageKey, int> storageMap(
        bmqtst::TestHelperUtil::allocator());
    storageMap.insert(bsl::make_pair(s2, 1));
    storageMap.insert(bsl::make_pair(s4, 2));
    storageMap.insert(bsl::make_pair(s6, 3));
    BMQTST_ASSERT_EQ(false, storageMap.insert(bsl::make_pair(s2, 1)).second);
    bsl::map<mqbu::StorageKey, int>::const_iterator it = storageMap.find(s4);
    BMQTST_ASSERT_EQ(true, storageMap.end() != it);
    BMQTST_ASSERT_EQ(s4, it->first);
    BMQTST_ASSERT_EQ(2, it->second);

    bsl::unordered_map<mqbu::StorageKey, int> unorderedStorageMap(
        bmqtst::TestHelperUtil::allocator());
    unorderedStorageMap.insert(bsl::make_pair(s2, 1));
    unorderedStorageMap.insert(bsl::make_pair(s4, 2));
    unorderedStorageMap.insert(bsl::make_pair(s6, 3));
    BMQTST_ASSERT_EQ(false,
                     unorderedStorageMap.insert(bsl::make_pair(s2, 1)).second);
    bsl::unordered_map<mqbu::StorageKey, int>::const_iterator uit =
        unorderedStorageMap.find(s4);
    BMQTST_ASSERT_EQ(s4, uit->first);
    BMQTST_ASSERT_EQ(2, uit->second);

    s4.reset();
    BMQTST_ASSERT_EQ(true, s4.isNull());

    PV("Ensure that unordered map compiles when custom hash algo is "
       "specified");
    bsl::unordered_map<mqbu::StorageKey,
                       int,
                       bslh::Hash<mqbu::StorageKeyHashAlgo> >
        myMap(bmqtst::TestHelperUtil::allocator());

    myMap.insert(bsl::make_pair(s6, 2));

    BMQTST_ASSERT_EQ(1u, myMap.count(s6));
}

void test3_streamout()
{
    bmqtst::TestHelper::printTestName("STREAM OUT");

    // Create StorageKey from valid hex rep
    const char k_HEX[] = "0123456789";

    mqbu::StorageKey s1(mqbu::StorageKey::HexRepresentation(), k_HEX);

    bmqu::MemOutStream osstr(bmqtst::TestHelperUtil::allocator());
    osstr << s1;

    bsl::string storageKeyStr(k_HEX, bmqtst::TestHelperUtil::allocator());

    BMQTST_ASSERT_EQ(storageKeyStr, osstr.str());

    PV("StorageKey [" << osstr.str() << "]");
}

void test4_defaultHashUniqueness()
// ------------------------------------------------------------------------
// DEFAULT HASH UNIQUENESS
//
// Concerns:
//   Verify the uniqueness of the hash of a StorageKey using default hash
//   algo.
//
// Plan:
//   - Generate a lots of StorageKeys, compute their hash, and measure some
//     collisions statistics.
//
// Testing:
//   Hash uniqueness of the generated StorageKeys.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("DEFAULT HASH UNIQUENESS");

    bmqtst::TestHelperUtil::ignoreCheckDefAlloc() = true;
    // Because there is no emplace on unordered_map, the temporary list
    // created upon insertion of objects in the map uses the default
    // allocator.

    enum {
        k_NUM_ELEMS = 10000  // 10K
    };

    typedef bsl::vector<mqbu::StorageKey> StorageKeys;

    // hash -> vector of corresponding StorageKeys
    bsl::unordered_map<size_t, StorageKeys> hashes(
        bmqtst::TestHelperUtil::allocator());
    StorageKeys keys(bmqtst::TestHelperUtil::allocator());

    hashes.reserve(k_NUM_ELEMS);
    generateStorageKeys(&keys, k_NUM_ELEMS);

    bsl::hash<mqbu::StorageKey> hasher;
    size_t                      maxCollisionsHash = 0;
    size_t                      maxCollisions     = 0;

    for (size_t i = 0; i < keys.size(); ++i) {
        const mqbu::StorageKey& currKey = keys[i];

        size_t hash = hasher(currKey);

        StorageKeys& keysByHash = hashes[hash];
        keysByHash.push_back(currKey);
        if (maxCollisions < keysByHash.size()) {
            maxCollisions     = keysByHash.size();
            maxCollisionsHash = hash;
        }
    }

    // Update this comment

    // Above value is just chosen after looking at the number of collisions
    // by running this test case manually.  In most runs, number of
    // collisions was in the range of [1, 1].
    const size_t k_MAX_EXPECTED_COLLISIONS = 2;

    BMQTST_ASSERT_LT(maxCollisions, k_MAX_EXPECTED_COLLISIONS);

    if (true || (maxCollisions >= k_MAX_EXPECTED_COLLISIONS)) {
        cout << "Number of collisions...............: "
             << k_NUM_ELEMS - hashes.size() << "\n"
             << "Hash collision percentage..........: "
             << 100 - 100.0f * (hashes.size() / k_NUM_ELEMS) << "%" << "\n"
             << "Max collisions.....................: " << maxCollisions
             << "\n"
             << "Hash...............................: " << maxCollisionsHash
             << "\n"
             << "Num StorageKeys with that hash...........: "
             << hashes[maxCollisionsHash].size() << "\n"
             << "StorageKeys with the highest collisions..: " << "\n";

        const StorageKeys& collidingKeys = hashes[maxCollisionsHash];
        for (size_t i = 0; i < collidingKeys.size(); ++i) {
            cout << "  ";
            collidingKeys[i].print(cout);
            cout << "\n";
        }
    }
}

void test5_customHashUniqueness()
// ------------------------------------------------------------------------
// DEFAULT HASH UNIQUENESS
//
// Concerns:
//   Verify the uniqueness of the hash of a StorageKey using custom hash
//   algo.
//
// Plan:
//   - Generate a lots of StorageKeys, compute their hash, and measure some
//     collisions statistics.
//
// Testing:
//   Hash uniqueness of the generated StorageKeys.
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CUSTOM HASH UNIQUENESS");

    bmqtst::TestHelperUtil::ignoreCheckDefAlloc() = true;
    // Because there is no emplace on unordered_map, the temporary list
    // created upon insertion of objects in the map uses the default
    // allocator.

    BSLS_KEYWORD_CONSTEXPR bsl::size_t k_NUM_ELEMS = 10000;  // 10K

    typedef bsl::vector<mqbu::StorageKey> StorageKeys;

    // hash -> vector of corresponding StorageKeys
    bsl::unordered_map<size_t, StorageKeys> hashes(
        bmqtst::TestHelperUtil::allocator());
    StorageKeys keys(bmqtst::TestHelperUtil::allocator());

    hashes.reserve(k_NUM_ELEMS);
    generateStorageKeys(&keys, k_NUM_ELEMS);

    bslh::Hash<mqbu::StorageKeyHashAlgo> hasher;
    size_t                               maxCollisionsHash = 0;
    size_t                               maxCollisions     = 0;

    // Generate hashes and keep track of recurring hashes
    for (size_t i = 0; i < keys.size(); ++i) {
        const mqbu::StorageKey& currKey = keys[i];

        size_t hash = hasher(currKey);

        StorageKeys& keysByHash = hashes[hash];
        keysByHash.push_back(currKey);
        if (maxCollisions < keysByHash.size()) {
            maxCollisions     = keysByHash.size();
            maxCollisionsHash = hash;
        }
    }

    // Update this comment

    // Above value is just chosen after looking at the number of collisions
    // by running this test case manually.  In most runs, number of
    // collisions was in the range of [1, 2].
    const size_t k_MAX_EXPECTED_COLLISIONS = 3;

    BMQTST_ASSERT_LT(maxCollisions, k_MAX_EXPECTED_COLLISIONS);

    if (true || (maxCollisions >= k_MAX_EXPECTED_COLLISIONS)) {
        cout << "Number of collisions...............: "
             << k_NUM_ELEMS - hashes.size() << "\n"
             << "Hash collision percentage..........: "
             << 100 - 100.0f * hashes.size() / k_NUM_ELEMS << "%" << "\n"
             << "Max collisions.....................: " << maxCollisions
             << "\n"
             << "Hash...............................: " << maxCollisionsHash
             << "\n"
             << "Num StorageKeys with that hash...........: "
             << hashes[maxCollisionsHash].size() << "\n"
             << "StorageKeys with the highest collisions..: " << "\n";

        const StorageKeys& collidingKeys = hashes[maxCollisionsHash];
        for (size_t i = 0; i < collidingKeys.size(); ++i) {
            cout << "  ";
            collidingKeys[i].print(cout);
            cout << "\n";
        }
    }
}

// ============================================================================
//                              PERFORMANCE TESTS
// ----------------------------------------------------------------------------

/// @brief Add a row with benchmark results to the specified `table`.
///
/// @param table    The table to update.
/// @param name     The name of the row.
/// @param numOps   The number of measured operations.
/// @param elapsed  The total time of all operations, in nanoseconds.
void addRow(bmqtst::Table*     table,
            bsl::string_view   name,
            size_t             numOps,
            bsls::Types::Int64 elapsed)
{
    BSLS_ASSERT_SAFE(table);
    BSLS_ASSERT_SAFE(0 < numOps);

    table->column("Name").insertValue(name);
    table->column("Ops").insertValue(static_cast<bsls::Types::Uint64>(numOps));
    table->column("Time (ns)")
        .insertValue(static_cast<bsls::Types::Uint64>(elapsed));
    table->column("Per op (ns)")
        .insertValue(static_cast<bsls::Types::Uint64>(elapsed / numOps));
}

/// @brief Construct keys with the default constructor.
struct DefaultCtor {
    size_t d_numIterations;

    /// @brief Create an object constructing the specified `numIterations`
    ///        keys.
    explicit DefaultCtor(size_t numIterations)
    : d_numIterations(numIterations)
    {
    }

    /// @brief Construct the keys.
    ///
    /// @return The number of constructed keys.
    size_t operator()() const
    {
        // Alternate keys so the compiler cannot skip the construction.
        bsl::array<mqbu::StorageKey, 2> keys;
        volatile char                   sink;  // to prevent optimization
        for (size_t i = 0; i < d_numIterations; ++i) {
            keys[i & 1] = mqbu::StorageKey();
            sink        = keys[0].data()[0];
        }
        (void)sink;
        return d_numIterations;
    }
};

/// @brief Construct keys from binary data.
struct BinaryCtor {
    // Alternate inputs so the compiler cannot skip the construction.
    bsl::array<const char*, 2> d_data;
    size_t                     d_numIterations;

    /// @brief Create an object constructing the specified `numIterations`
    ///        keys from binary data.
    explicit BinaryCtor(size_t numIterations)
    : d_numIterations(numIterations)
    {
        d_data[0] = "ABCDE";
        d_data[1] = "12345";
    }

    /// @brief Construct the keys.
    ///
    /// @return The number of constructed keys.
    size_t operator()() const
    {
        volatile char sink;  // to prevent optimization
        for (size_t i = 0; i < d_numIterations; ++i) {
            mqbu::StorageKey key(mqbu::StorageKey::BinaryRepresentation(),
                                 d_data[i & 1]);
            sink = key.data()[0];
        }
        (void)sink;
        return d_numIterations;
    }
};

/// @brief Construct keys from a hex string.
struct HexCtor {
    // Alternate inputs so the compiler cannot skip the construction.
    bsl::array<const char*, 2> d_data;
    size_t                     d_numIterations;

    /// @brief Create an object constructing the specified `numIterations`
    ///        keys from hex data.
    explicit HexCtor(size_t numIterations)
    : d_numIterations(numIterations)
    {
        d_data[0] = "ABCDEF1234";
        d_data[1] = "0123456789";
    }

    /// @brief Construct the keys.
    ///
    /// @return The number of constructed keys.
    size_t operator()() const
    {
        volatile char sink;  // to prevent optimization
        for (size_t i = 0; i < d_numIterations; ++i) {
            mqbu::StorageKey key(mqbu::StorageKey::HexRepresentation(),
                                 d_data[i & 1]);
            sink = key.data()[0];
        }
        (void)sink;
        return d_numIterations;
    }
};

/// @brief Construct keys from an integer.
struct IntCtor {
    // Alternate inputs so the compiler cannot skip the construction.
    bsl::array<unsigned int, 2> d_data;
    size_t                      d_numIterations;

    /// @brief Create an object constructing the specified `numIterations`
    ///        keys from integers.
    explicit IntCtor(size_t numIterations)
    : d_numIterations(numIterations)
    {
        d_data[0] = 12345u;
        d_data[1] = 67890u;
    }

    /// @brief Construct the keys.
    ///
    /// @return The number of constructed keys.
    size_t operator()() const
    {
        volatile char sink;  // to prevent optimization
        for (size_t i = 0; i < d_numIterations; ++i) {
            mqbu::StorageKey key(d_data[i & 1]);
            sink = key.data()[4];
        }
        (void)sink;
        return d_numIterations;
    }
};

/// @brief Measure the specified `construct` and add the results to the
///        specified `table`.
///
/// @param table      The table to update.
/// @param name       The name of the row.
/// @param construct  The function that constructs keys and returns their
///                   number.
void benchmarkCtor(bmqtst::Table*                 table,
                   bsl::string_view               name,
                   const bsl::function<size_t()>& construct)
{
    BSLS_ASSERT_SAFE(table);

    const bsls::Types::Int64 begin         = bsls::TimeUtil::getTimer();
    const size_t             numIterations = construct();
    const bsls::Types::Int64 elapsed = bsls::TimeUtil::getTimer() - begin;

    addRow(table, name, numIterations, elapsed);
}

/// @brief Measure hashing of a `StorageKey` with `HASHER` and add the
///        results to the specified `table`.
///
/// @param table          The table to update.
/// @param name           The name of the row.
/// @param numIterations  The number of hash computations.
template <class HASHER>
void benchmarkHash(bmqtst::Table*   table,
                   bsl::string_view name,
                   size_t           numIterations)
{
    BSLS_ASSERT_SAFE(table);
    BSLS_ASSERT_SAFE(0 < numIterations);

    HASHER hasher;
    // Alternate keys so the compiler cannot skip the hashing.
    const bsl::array<mqbu::StorageKey, 2> keys = {
        {mqbu::StorageKey(mqbu::StorageKey::HexRepresentation(), "ABCDEF1234"),
         mqbu::StorageKey()}};

    const bsls::Types::Int64 begin = bsls::TimeUtil::getTimer();
    volatile size_t          sink;  // to prevent optimization
    for (size_t i = 0; i < numIterations; ++i) {
        sink = hasher(keys[i & 1]);
    }
    (void)sink;
    const bsls::Types::Int64 elapsed = bsls::TimeUtil::getTimer() - begin;

    addRow(table, name, numIterations, elapsed);
}

/// @brief Measure insertion of the specified `keys` into a `MAP` that has
///        room for all of them, and add the results to the specified `table`.
///
/// @param table  The table to update.
/// @param name   The name of the row.
/// @param keys   The keys to insert.
template <class MAP>
void benchmarkInsert(bmqtst::Table*                       table,
                     bsl::string_view                     name,
                     const bsl::vector<mqbu::StorageKey>& keys)
{
    BSLS_ASSERT_SAFE(table);
    BSLS_ASSERT_SAFE(!keys.empty());

    MAP map(keys.size(), bmqtst::TestHelperUtil::allocator());

    // Warmup: add keys but do not measure time
    for (size_t i = 0; i < keys.size(); ++i) {
        map.insert(bsl::make_pair(keys[i], i));
    }
    map.clear();

    // Measure time on the second pass
    const bsls::Types::Int64 begin = bsls::TimeUtil::getTimer();
    for (size_t i = 0; i < keys.size(); ++i) {
        map.insert(bsl::make_pair(keys[i], i));
    }
    const bsls::Types::Int64 elapsed = bsls::TimeUtil::getTimer() - begin;

    addRow(table, name, keys.size(), elapsed);
}

static void testN1_hashBenchmark()
// ------------------------------------------------------------------------
// HASH BENCHMARK
//
// Concerns:
//   Compare the speed of hashing a StorageKey using the default and the
//   custom hashing algorithms.
//
// Plan:
//   - Compute the hash of a StorageKey in a timed loop for each algorithm.
//
// Testing:
//   NA
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("HASH BENCHMARK");

    typedef bsl::hash<mqbu::StorageKey>          DefaultHash;
    typedef bslh::Hash<mqbu::StorageKeyHashAlgo> CustomHash;

    const size_t k_NUM_ITERATIONS = 100000000;  // 100M

    bmqtst::Table table(bmqtst::TestHelperUtil::allocator());

    benchmarkHash<DefaultHash>(&table, "bsl::hash", k_NUM_ITERATIONS);
    benchmarkHash<CustomHash>(&table, "StorageKeyHashAlgo", k_NUM_ITERATIONS);

    table.print(bsl::cout);
}

static void testN2_hashTableBenchmark()
// ------------------------------------------------------------------------
// HASH TABLE BENCHMARK
//
// Concerns:
//   Compare the speed of insert() in a bsl::unordered_map with
//   KEY=mqbu::StorageKey using the default and the custom hashing
//   algorithms.
//
// Testing:
//   NA
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("HASH TABLE BENCHMARK");

    typedef bsl::unordered_map<mqbu::StorageKey, size_t> DefaultHashMap;
    typedef bsl::unordered_map<mqbu::StorageKey,
                               size_t,
                               bslh::Hash<mqbu::StorageKeyHashAlgo> >
        CustomHashMap;

    const size_t k_NUM_ELEMS = 100000;  // 100K

    bsl::vector<mqbu::StorageKey> keys(bmqtst::TestHelperUtil::allocator());
    generateStorageKeys(&keys, k_NUM_ELEMS);

    bmqtst::Table table(bmqtst::TestHelperUtil::allocator());

    benchmarkInsert<DefaultHashMap>(&table, "bsl::hash", keys);
    benchmarkInsert<CustomHashMap>(&table, "StorageKeyHashAlgo", keys);

    table.print(bsl::cout);
}

static void testN3_orderedMapBenchmark()
// ------------------------------------------------------------------------
// ORDERED HASH MAP BENCHMARK
//
// Concerns:
//   Compare the speed of insert() in a bmqc::OrderedHashMap with
//   KEY=mqbu::StorageKey using the default and the custom hashing
//   algorithms.
//
// Testing:
//   NA
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("ORDERED HASH MAP BENCHMARK");

    typedef bmqc::OrderedHashMap<mqbu::StorageKey, size_t> DefaultHashMap;
    typedef bmqc::OrderedHashMap<mqbu::StorageKey,
                                 size_t,
                                 bslh::Hash<mqbu::StorageKeyHashAlgo> >
        CustomHashMap;

    const size_t k_NUM_ELEMS = 100000;  // 100K

    bsl::vector<mqbu::StorageKey> keys(bmqtst::TestHelperUtil::allocator());
    generateStorageKeys(&keys, k_NUM_ELEMS);

    bmqtst::Table table(bmqtst::TestHelperUtil::allocator());

    benchmarkInsert<DefaultHashMap>(&table, "bsl::hash", keys);
    benchmarkInsert<CustomHashMap>(&table, "StorageKeyHashAlgo", keys);

    table.print(bsl::cout);
}

static void testN4_constructorBenchmark()
// ------------------------------------------------------------------------
// CONSTRUCTOR BENCHMARK
//
// Concerns:
//   Compare the speed of the StorageKey constructors.
//
// Testing:
//   NA
// ------------------------------------------------------------------------
{
    bmqtst::TestHelper::printTestName("CONSTRUCTOR BENCHMARK");

    const size_t k_NUM_ITERATIONS = 10000000;  // 10M

    bmqtst::Table table(bmqtst::TestHelperUtil::allocator());

    benchmarkCtor(&table, "default", DefaultCtor(k_NUM_ITERATIONS));
    benchmarkCtor(&table, "binary", BinaryCtor(k_NUM_ITERATIONS));
    benchmarkCtor(&table, "hex", HexCtor(k_NUM_ITERATIONS));
    benchmarkCtor(&table, "unsigned int", IntCtor(k_NUM_ITERATIONS));

    table.print(bsl::cout);
}

}  // close unnamed namespace

// ============================================================================
//                                 MAIN PROGRAM
// ----------------------------------------------------------------------------

int main(int argc, char* argv[])
{
    bsls::TimeUtil::initialize();

    TEST_PROLOG(bmqtst::TestHelper::e_DEFAULT);

    switch (_testCase) {
    case 0:
    case 5: test5_customHashUniqueness(); break;
    case 4: test4_defaultHashUniqueness(); break;
    case 3: test3_streamout(); break;
    case 2: test2_breathingTest(); break;
    case 1: test1_StorageKeyHexUtil(); break;
    case -1: testN1_hashBenchmark(); break;
    case -2: testN2_hashTableBenchmark(); break;
    case -3: testN3_orderedMapBenchmark(); break;
    case -4: testN4_constructorBenchmark(); break;
    default: {
        cerr << "WARNING: CASE '" << _testCase << "' NOT FOUND." << "\n";
        bmqtst::TestHelperUtil::testStatus() = -1;
    } break;
    }
    TEST_EPILOG(bmqtst::TestHelper::e_CHECK_GBL_ALLOC);
}

// ----------------------------------------------------------------------------
