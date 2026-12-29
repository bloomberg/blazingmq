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
#include <mqbpoly_policies.h>

// BMQ
#include <bmqt_uri.h>

// BDE
#include <bdlb_pairutil.h>
#include <bdlma_localsequentialallocator.h>
#include <bdlpcre_regex.h>
#include <bsl_algorithm.h>
#include <bsl_optional.h>
#include <bsl_set.h>
#include <bsl_string_view.h>
#include <bsl_unordered_map.h>
#include <bsl_variant.h>
#include <bsl_vector.h>
#include <bsla_maybeunused.h>
#include <bsla_nodiscard.h>
#include <bslma_constructionutil.h>
#include <bslmf_assert.h>
#include <bslmf_movableref.h>

// Helpers for writing AA-aware move constructors
#define COPY_INIT(OBJ, FIELD) FIELD((OBJ).FIELD)
#define COPY_INIT_ALLOC(OBJ, FIELD, ALLOC) FIELD((OBJ).FIELD, ALLOC)
#define MOVE_FIELD(OBJ, FIELD)                                                \
    bslmf::MovableRefUtil::move(bslmf::MovableRefUtil::access(OBJ).FIELD)
#define MOVE_INIT(OBJ, FIELD) FIELD(MOVE_FIELD(OBJ, FIELD))
#define MOVE_INIT_ALLOC(OBJ, FIELD, ALLOC) FIELD(MOVE_FIELD(OBJ, FIELD), ALLOC)

namespace BloombergLP {
namespace mqbauthz {

namespace {

struct MatchesUri {
    const bmqt::Uri* d_uri;

    bool operator()(const Policy_UriResource& resource) const
    {
        return resource.matches(*d_uri);
    }
};

struct Policy_UriResourceMatcher {
    const bmqt::Uri* d_uri;

    bool operator()(bsl::monostate) const { return false; }
    bool operator()(Policy_UriResourceAll) const { return true; }
    bool operator()(const Policy_UriResourceDomain& domain) const
    {
        return d_uri->domain() == domain.domainName();
    }
    bool operator()(const Policy_UriResourceQueue& queue) const
    {
        return d_uri->domain() == queue.domainName() &&
               d_uri->queue() == queue.queueName();
    }
};

}  // anonymous namespace

// ==================
// Policy_UriResource
// ==================

// Guards against this assumption changing in bmqt::Uri
BSLMF_ASSERT(bmqt::Uri::k_QUEUENAME_MAX_LENGTH == 64);

const char* Policy_UriResource::k_PATTERN =
    "^(?:(?P<allResources>\\*)|"
    "(?P<domainResource>(?![^/]*\\.\\.)[a-zA-Z0-9_.-]+)"
    "(?:/(?P<queueResource>[a-zA-Z0-9_.-]{1,64}))?)\\z";

Policy_UriResourceDomain::Policy_UriResourceDomain(
    bsl::string_view      domainName,
    const allocator_type& allocator)
: d_domainName(domainName.data(), domainName.length(), allocator)
{
}

Policy_UriResourceDomain::Policy_UriResourceDomain(
    const Policy_UriResourceDomain& other,
    const allocator_type&           allocator)
: COPY_INIT_ALLOC(other, d_domainName, allocator)
{
}

Policy_UriResourceDomain::Policy_UriResourceDomain(
    bslmf::MovableRef<Policy_UriResourceDomain> other) BSLS_KEYWORD_NOEXCEPT
: MOVE_INIT(other, d_domainName)
{
}

Policy_UriResourceDomain::Policy_UriResourceDomain(
    bslmf::MovableRef<Policy_UriResourceDomain> other,
    const allocator_type&                       allocator)
: MOVE_INIT_ALLOC(other, d_domainName, allocator)
{
}

Policy_UriResourceDomain&
Policy_UriResourceDomain::operator=(const Policy_UriResourceDomain& other)
{
    if (this == &other) {
        return *this;  // RETURN
    }

    d_domainName = other.d_domainName;
    return *this;
}

Policy_UriResourceDomain& Policy_UriResourceDomain::operator=(
    bslmf::MovableRef<Policy_UriResourceDomain> other)
{
    Policy_UriResourceDomain& otherRef = other;
    if (this == &otherRef) {
        return *this;  // RETURN
    }

    d_domainName = MOVE_FIELD(other, d_domainName);
    return *this;
}

Policy_UriResourceDomain::allocator_type
Policy_UriResourceDomain::get_allocator() const
{
    return d_domainName.get_allocator();
}

const bsl::string& Policy_UriResourceDomain::domainName() const
{
    return d_domainName;
}

Policy_UriResourceQueue::Policy_UriResourceQueue(
    bsl::string_view      domainName,
    bsl::string_view      queueName,
    const allocator_type& allocator)
: d_domainName(domainName.data(), domainName.length(), allocator)
, d_queueName(queueName.data(), queueName.length(), allocator)
{
}

Policy_UriResourceQueue::Policy_UriResourceQueue(
    const Policy_UriResourceQueue& other,
    const allocator_type&          allocator)
: COPY_INIT_ALLOC(other, d_domainName, allocator)
, COPY_INIT_ALLOC(other, d_queueName, allocator)
{
}

Policy_UriResourceQueue::Policy_UriResourceQueue(
    bslmf::MovableRef<Policy_UriResourceQueue> other) BSLS_KEYWORD_NOEXCEPT
: MOVE_INIT(other, d_domainName),
  MOVE_INIT(other, d_queueName)
{
}

Policy_UriResourceQueue::Policy_UriResourceQueue(
    bslmf::MovableRef<Policy_UriResourceQueue> other,
    const allocator_type&                      allocator)
: MOVE_INIT_ALLOC(other, d_domainName, allocator)
, MOVE_INIT_ALLOC(other, d_queueName, allocator)
{
}

Policy_UriResourceQueue&
Policy_UriResourceQueue::operator=(const Policy_UriResourceQueue& other)
{
    if (this == &other) {
        return *this;  // RETURN
    }

    d_domainName = other.d_domainName;
    d_queueName  = other.d_queueName;
    return *this;
}

Policy_UriResourceQueue& Policy_UriResourceQueue::operator=(
    bslmf::MovableRef<Policy_UriResourceQueue> other)
{
    Policy_UriResourceQueue& otherRef = other;
    if (this == &otherRef) {
        return *this;  // RETURN
    }

    d_domainName = MOVE_FIELD(other, d_domainName);
    d_queueName  = MOVE_FIELD(other, d_queueName);
    return *this;
}

Policy_UriResourceQueue::allocator_type
Policy_UriResourceQueue::get_allocator() const
{
    return d_domainName.get_allocator();
}

const bsl::string& Policy_UriResourceQueue::domainName() const
{
    return d_domainName;
}

const bsl::string& Policy_UriResourceQueue::queueName() const
{
    return d_queueName;
}

Policy_UriResource::Policy_UriResource()
: d_resource()
{
}

Policy_UriResource::Policy_UriResource(const allocator_type& allocator)
: d_resource(bsl::allocator_arg, allocator)
{
}

Policy_UriResource::Policy_UriResource(const Policy_UriResource& other,
                                       const allocator_type&     allocator)
: d_resource(bsl::allocator_arg, allocator, other.d_resource)
{
}

Policy_UriResource::Policy_UriResource(
    bslmf::MovableRef<Policy_UriResource> other) BSLS_KEYWORD_NOEXCEPT
: MOVE_INIT(other, d_resource)
{
}

Policy_UriResource::Policy_UriResource(
    bslmf::MovableRef<Policy_UriResource> other,
    const allocator_type&                 allocator)
: d_resource(bsl::allocator_arg, allocator, MOVE_FIELD(other, d_resource))
{
}

Policy_UriResource&
Policy_UriResource::operator=(const Policy_UriResource& other)
{
    if (this == &other) {
        return *this;  // RETURN
    }

    d_resource = other.d_resource;
    return *this;
}

Policy_UriResource&
Policy_UriResource::operator=(bslmf::MovableRef<Policy_UriResource> other)
{
    Policy_UriResource& otherRef = other;
    if (this == &otherRef) {
        return *this;  // RETURN
    }

    d_resource = MOVE_FIELD(other, d_resource);
    return *this;
}

Policy_UriResource::allocator_type Policy_UriResource::get_allocator() const
{
    return d_resource.get_allocator();
}

BSLA_NODISCARD
int Policy_UriResource::parse(Policy_UriResource* result,
                              bsl::string_view    resourcePattern)
{
    enum { k_OK = 0, k_NO_MATCH };

    bdlpcre::RegEx uriResourcePattern;
    uriResourcePattern.prepare(NULL, NULL, k_PATTERN);

    typedef bsl::vector<bsl::string_view> PatternMatches;
    PatternMatches                        matches;
    if (bdlpcre::RegEx::k_STATUS_SUCCESS !=
        uriResourcePattern.match(&matches, resourcePattern)) {
        return k_NO_MATCH;
    }

    result->d_resource.emplace<bsl::monostate>();

    // Empty strings in matches indicate the pattern was not found.

    if (!matches[uriResourcePattern.subpatternIndex("allResources")].empty()) {
        result->d_resource.emplace<Policy_UriResourceAll>();
    }
    else {
        bsl::string_view domainName =
            matches[uriResourcePattern.subpatternIndex("domainResource")];
        bsl::string_view queueName =
            matches[uriResourcePattern.subpatternIndex("queueResource")];

        if (queueName.empty()) {
            result->d_resource.emplace<Policy_UriResourceDomain>(domainName);
        }
        else if (!domainName.empty()) {
            result->d_resource.emplace<Policy_UriResourceQueue>(domainName,
                                                                queueName);
        }
        else {
            // This shouldn't be possible but if the regex is wrong it
            // might be possible to get here.
            return k_NO_MATCH;  // RETURN
        }
    }

    return k_OK;
}

bool Policy_UriResource::matches(const bmqt::Uri& uri) const
{
    Policy_UriResourceMatcher matcher = {&uri};
    return bsl::visit(matcher, d_resource);
}

// =================
// Policy_Permission
// =================

Policy_Permission::Policy_Permission()
: d_id()
, d_connectClient(false)
, d_connectProxy(false)
, d_connectAdmin(false)
, d_connectClusterNode(false)
, d_queueRead()
, d_queueWrite()
, d_executeAdminCommand(false)
{
}

Policy_Permission::Policy_Permission(const allocator_type& allocator)
: d_id(allocator.mechanism())
, d_connectClient(false)
, d_connectProxy(false)
, d_connectAdmin(false)
, d_connectClusterNode(false)
, d_queueRead(allocator)
, d_queueWrite(allocator)
, d_executeAdminCommand(false)
{
}

Policy_Permission::Policy_Permission(const Policy_Permission& other,
                                     const allocator_type&    allocator)
: COPY_INIT_ALLOC(other, d_id, allocator.mechanism())
, COPY_INIT(other, d_connectClient)
, COPY_INIT(other, d_connectProxy)
, COPY_INIT(other, d_connectAdmin)
, COPY_INIT(other, d_connectClusterNode)
, COPY_INIT_ALLOC(other, d_queueRead, allocator)
, COPY_INIT_ALLOC(other, d_queueWrite, allocator)
, COPY_INIT(other, d_executeAdminCommand)
{
}

Policy_Permission& Policy_Permission::operator=(const Policy_Permission& other)
{
    if (this == &other) {
        return *this;  // RETURN
    }

    d_id                  = other.d_id;
    d_connectClient       = other.d_connectClient;
    d_connectProxy        = other.d_connectProxy;
    d_connectAdmin        = other.d_connectAdmin;
    d_connectClusterNode  = other.d_connectClusterNode;
    d_queueRead           = other.d_queueRead;
    d_queueWrite          = other.d_queueWrite;
    d_executeAdminCommand = other.d_executeAdminCommand;

    return *this;
}

Policy_Permission::Policy_Permission(
    bslmf::MovableRef<Policy_Permission> other) BSLS_KEYWORD_NOEXCEPT
: MOVE_INIT(other, d_id),
  MOVE_INIT(other, d_connectClient),
  MOVE_INIT(other, d_connectProxy),
  MOVE_INIT(other, d_connectAdmin),
  MOVE_INIT(other, d_connectClusterNode),
  MOVE_INIT(other, d_queueRead),
  MOVE_INIT(other, d_queueWrite),
  MOVE_INIT(other, d_executeAdminCommand)
{
}

Policy_Permission::Policy_Permission(
    bslmf::MovableRef<Policy_Permission> other,
    const allocator_type&                allocator)
: MOVE_INIT_ALLOC(other, d_id, allocator.mechanism())
, MOVE_INIT(other, d_connectClient)
, MOVE_INIT(other, d_connectProxy)
, MOVE_INIT(other, d_connectAdmin)
, MOVE_INIT(other, d_connectClusterNode)
, MOVE_INIT_ALLOC(other, d_queueRead, allocator)
, MOVE_INIT_ALLOC(other, d_queueWrite, allocator)
, MOVE_INIT(other, d_executeAdminCommand)
{
}

Policy_Permission&
Policy_Permission::operator=(bslmf::MovableRef<Policy_Permission> other)
{
    Policy_Permission& otherRef = other;
    if (this == &otherRef) {
        return *this;  // RETURN
    }

    d_id                  = MOVE_FIELD(other, d_id);
    d_connectClient       = otherRef.d_connectClient;
    d_connectProxy        = otherRef.d_connectProxy;
    d_connectAdmin        = otherRef.d_connectAdmin;
    d_connectClusterNode  = otherRef.d_connectClusterNode;
    d_queueRead           = MOVE_FIELD(other, d_queueRead);
    d_queueWrite          = MOVE_FIELD(other, d_queueWrite);
    d_executeAdminCommand = otherRef.d_executeAdminCommand;

    return *this;
}

Policy_Permission::allocator_type Policy_Permission::get_allocator() const
{
    return d_queueRead.get_allocator();
}

int Policy_Permission::updateAction(const bsl::string&  action,
                                    const ResourceList& resources)
{
    enum { k_OK = 0, k_INVALID_ACTION, k_INVALID_RESOURCE };

    if (action == "connectClient") {
        d_connectClient = true;
    }
    else if (action == "connectProxy") {
        d_connectProxy = true;
    }
    else if (action == "connectAdmin") {
        d_connectAdmin = true;
    }
    else if (action == "connectClusterNode") {
        d_connectClusterNode = true;
    }
    else if (action == "queueRead" || action == "queueWrite") {
        UriResourceList* target = action == "queueRead" ? &d_queueRead
                                                        : &d_queueWrite;
        if (0 != parseResources(target, resources)) {
            return k_INVALID_RESOURCE;  // RETURN
        }
    }
    else if (action == "executeAdminCommand") {
        d_executeAdminCommand = true;
    }
    else {
        return k_INVALID_ACTION;
    }

    return k_OK;
}

int Policy_Permission::parseResources(UriResourceList*    result,
                                      const ResourceList& resources)
{
    enum { k_OK = 0, k_INVALID_RESOURCE };

    result->clear();
    result->reserve(resources.size());

    for (ResourceList::const_iterator it  = resources.cbegin(),
                                      end = resources.cend();
         it != end;
         ++it) {
        result->emplace_back();
        if (0 != Policy_UriResource::parse(&result->back(), it->id())) {
            return k_INVALID_RESOURCE;  // RETURN
        }
    }

    return k_OK;
}

bool Policy_Permission::matchUri(bsl::string_view       uriStr,
                                 const UriResourceList& resources)
{
    /*
    Ok so we need to define the syntax of patterns on URI matching
    It seems like we could define 3-ish categories:

    1. Domain-level
    "bmq-domain-name"

    2. Queue-level
    "bmq-domain-name/queue-name"

    3. Allow-all
    "*"

    */
    if (resources.empty()) {
        return false;  // RETURN
    }

    bdlma::LocalSequentialAllocator<256> localAllocator;
    bmqt::Uri                            uri(&localAllocator);
    int rc = bmqt::UriParser::parse(&uri, NULL, uriStr);
    if (rc != 0) {
        // Invalid URIs don't match
        return false;
    }

    MatchesUri matchesUri = {&uri};
    return bsl::find_if(resources.cbegin(), resources.cend(), matchesUri) !=
           resources.cend();
}

BSLA_NODISCARD
int Policy_Permission::parse(Policy_Permission*     result,
                             const mqbpoly::Role&   role,
                             const bsl::allocator<> allocator)
{
    enum {
        k_OK = 0,
        k_NON_UNIQUE_ACTIONS,
    };

    *result      = Policy_Permission(allocator);
    result->d_id = role.id();

    // Validate uniqueness of actions
    bsl::set<bsl::string> actions;

    for (bsl::vector<mqbpoly::Permission>::const_iterator
             it  = role.permissions().cbegin(),
             end = role.permissions().cend();
         it != end;
         ++it) {
        // Validate action uniqueness
        bsl::set<bsl::string>::const_iterator pos        = actions.cend();
        bool                                  isInserted = false;
        bdlb::PairUtil::tie(pos, isInserted) = actions.emplace(it->action());
        if (!isInserted) {
            return k_NON_UNIQUE_ACTIONS;  // RETURN
        }

        // Parse the action
        int rc = result->updateAction(it->action(), it->resources());
        if (rc != 0) {
            return rc;  // RETURN
        }
    }

    return k_OK;
}

bool Policy_Permission::isConnectClientAllowed() const
{
    return d_connectClient;
}

bool Policy_Permission::isConnectProxyAllowed() const
{
    return d_connectProxy;
}

bool Policy_Permission::isConnectAdminAllowed() const
{
    return d_connectAdmin;
}

bool Policy_Permission::isConnectClusterNodeAllowed() const
{
    return d_connectClusterNode;
}

bool Policy_Permission::isQueueReadAllowed(bsl::string_view uri) const
{
    return matchUri(uri, d_queueRead);
}

bool Policy_Permission::isQueueWriteAllowed(bsl::string_view uri) const
{
    return matchUri(uri, d_queueWrite);
}

bool Policy_Permission::isExecuteAdminCommandAllowed(
    BSLA_MAYBE_UNUSED bsl::string_view command) const
{
    return d_executeAdminCommand;
}

// ======
// Policy
// ======

Policy::Policy()
: d_rolePermissions()
{
    // NOTHING
}

Policy::Policy(const allocator_type& allocator)
: d_rolePermissions(allocator)
{
    // NOTHING
}

Policy::Policy(const Policy& other, const allocator_type& allocator)
: COPY_INIT_ALLOC(other, d_rolePermissions, allocator)
{
    // NOTHING
}

Policy& Policy::operator=(const Policy& other)
{
    if (this == &other) {
        return *this;  // RETURN
    }

    d_rolePermissions = other.d_rolePermissions;

    return *this;
}

Policy::Policy(bslmf::MovableRef<Policy> other) BSLS_KEYWORD_NOEXCEPT
: MOVE_INIT(other, d_rolePermissions)
{
    // NOTHING
}

Policy::Policy(bslmf::MovableRef<Policy> other,
               const allocator_type&     allocator)
: MOVE_INIT_ALLOC(other, d_rolePermissions, allocator)
{
}

Policy& Policy::operator=(bslmf::MovableRef<Policy> other)
{
    Policy& otherRef = other;
    if (this == &otherRef) {
        return *this;  // RETURN
    }

    d_rolePermissions = MOVE_FIELD(other, d_rolePermissions);

    return *this;
}

Policy::~Policy() BSLS_KEYWORD_NOEXCEPT
{
    // NOTHING
}

int Policy::parse(Policy*                 result,
                  const mqbpoly::Policy&  policy,
                  const bsl::allocator<>& allocator)
{
    enum {
        k_OK = 0,
        k_NON_UNQIUE_IDENTITIES,
        k_INVALID_PERMISSION,
    };

    // 1. each role is unique
    // 2. each resource within a permission has a unique action
    // 3. resource identifiers are valid
    RoleMap roles(allocator);
    for (bsl::vector<mqbpoly::Role>::const_iterator
             it  = policy.roles().cbegin(),
             end = policy.roles().cend();
         it != end;
         ++it) {
        // Validate the permission
        Permission permission(allocator);
        int        rc = Permission::parse(&permission, *it, allocator);
        if (rc != 0) {
            return k_INVALID_PERMISSION;
        }

        // Insert the validated permission into the roles map
        RoleMap::const_iterator position   = roles.cend();
        bool                    isInserted = false;
        bdlb::PairUtil::tie(position, isInserted) =
            roles.emplace(it->id(), bslmf::MovableRefUtil::move(permission));
        if (!isInserted) {
            return k_NON_UNQIUE_IDENTITIES;  // RETURN
        }
    }

    bslma::ConstructionUtil::construct(result, allocator);
    result->d_rolePermissions = bslmf::MovableRefUtil::move(roles);

    return k_OK;
}

bsl::optional<const Policy::Permission*>
Policy::get(bsl::string_view role) const
{
    bsl::optional<const Permission*>     result;
    bdlma::LocalSequentialAllocator<128> localAllocator;
    mqbpoly::Identity                    key(&localAllocator);
    key.name().assign(role.data(), role.length());
    RoleMap::const_iterator permIt = d_rolePermissions.find(key);
    if (permIt != d_rolePermissions.cend()) {
        result = &permIt->second;
    }
    return result;
}

Policy::allocator_type Policy::get_allocator() const
{
    return d_rolePermissions.get_allocator();
}

}  // namespace mqbauthz
}  // namespace BloombergLP
