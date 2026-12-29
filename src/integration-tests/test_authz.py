# Copyright 2026 Bloomberg Finance L.P.
# SPDX-License-Identifier: Apache-2.0
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""
Authorization test suite using ONLY built-in authorizer.

This test suite validates authentication logic without any external plugins.
All tests use the built-in authorizer:
  - DefaultAuthorizer: Authorizes principals using policy documents defined in mqbpoly

This approach tests authorization scenarios without needing external plugins.
"""

import json
from pathlib import Path

import blazingmq.dev.it.testconstants as tc
import pytest
from blazingmq.dev.configurator.localsite import LocalSite
from blazingmq.dev.it.fixtures import (
    Cluster,
    order,
    start_cluster,
    tweak,
)
from blazingmq.dev.it.process.admin import AdminClient
from blazingmq.dev.it.process.client import Client
from blazingmq.dev.it.process.rawclient import RawClient
from blazingmq.schemas.mqbcfg import (
    AuthorizerConfig,
    AuthorizerPluginConfig,
    PluginSettingKeyValue,
    PluginSettingValue,
)

pytestmark = order(99)


# ==============================================================================
# Basic Authentication Tests
# ==============================================================================

POLICY_DEFS = {
    "simple": {
        "roles": [
            {
                "id": {"name": "anonymous"},
                "permissions": [
                    {"action": "connectClient"},
                    {"action": "queueRead", "resources": [{"id": "*"}]},
                    {"action": "queueWrite", "resources": [{"id": "*"}]},
                ],
            }
        ]
    },
    "queue_read_only": {
        "roles": [
            {
                "id": {"name": "anonymous"},
                "permissions": [
                    {"action": "connectClient"},
                    {"action": "queueRead", "resources": [{"id": "*"}]},
                ],
            }
        ]
    },
    "admin_connect_only": {
        "roles": [
            {
                "id": {"name": "anonymous"},
                "permissions": [
                    {"action": "connectAdmin"},
                ],
            }
        ]
    },
    "admin_full": {
        "roles": [
            {
                "id": {"name": "anonymous"},
                "permissions": [
                    {"action": "connectAdmin"},
                    {"action": "executeAdminCommand"},
                ],
            }
        ]
    },
}

HELP_RESPONSE = "This process responds to the following CMD subcommands:"
NOT_AUTHORIZED_RESPONSE = "Admin command not authorized"


@pytest.fixture()
def policies(tmp_path: Path):
    d = tmp_path / "policies"
    d.mkdir()
    policy_paths = {}
    for fname, policy in POLICY_DEFS.items():
        policy_file = d / f"{fname}.json"
        policy_file.write_text(json.dumps(policy))
        policy_paths[fname] = policy_file
    return policy_paths


def configure_cluster_policy(cluster: Cluster, policy: Path) -> None:
    config = cluster.configurator
    for broker in config.brokers.values():
        assert broker.config.app_config is not None
        broker.config.app_config.authorization = AuthorizerConfig(
            authorizer=AuthorizerPluginConfig(
                name="DefaultAuthorizer",
                settings=[
                    PluginSettingKeyValue(
                        key="policyPath",
                        value=PluginSettingValue(string_val=str(policy)),
                    )
                ],
            )
        )
        broker_config_site = LocalSite(cluster.work_dir / broker.name)
        config.deploy_broker_config(broker, broker_config_site)


@start_cluster(start=False)
def test_authorize_basic_success(
    policies,
    single_node: Cluster,
) -> None:
    """Test successful authentication with built-in DefaultAuthorizer."""
    configure_cluster_policy(single_node, policies["simple"])
    single_node.start(wait_ready=True)

    client = RawClient()
    admin_host, admin_port = single_node.admin_endpoint
    assert admin_host is not None
    assert admin_port is not None
    client.open_channel(admin_host, admin_port)

    nego_resp = client.negotiate()
    assert nego_resp["brokerResponse"]["result"]["code"] == 0

    client.stop()


@tweak.broker.app_config.authentication(
    {
        "authenticators": [
            {
                "name": "BasicAuthenticator",
                "settings": [
                    {"key": "user1", "value": {"stringVal": "password1"}},
                ],
            }
        ]
    }
)
@start_cluster(start=False)
def test_authorize_deny_unknown_user(
    policies,
    single_node: Cluster,
) -> None:
    """Test successful authentication with built-in DefaultAuthorizer."""
    configure_cluster_policy(single_node, policies["simple"])
    single_node.start(wait_ready=True)

    client = RawClient()
    admin_host, admin_port = single_node.admin_endpoint
    assert admin_host is not None
    assert admin_port is not None
    client.open_channel(admin_host, admin_port)

    auth_resp = client.authenticate("Basic", "user1:password1")
    assert auth_resp["authenticationResponse"]["status"]["code"] == 0

    nego_resp = client.negotiate()
    assert nego_resp["brokerResponse"]["result"]["code"] != 0

    client.stop()


def connect_admin(cluster: Cluster) -> AdminClient:
    """Open an admin session to the specified `cluster`."""
    admin = AdminClient()
    admin_host, admin_port = cluster.admin_endpoint
    assert admin_host is not None
    assert admin_port is not None
    admin.open_channel(admin_host, admin_port)

    nego_resp = admin.negotiate({"clientType": "E_TCPADMIN"})
    assert nego_resp["brokerResponse"]["result"]["code"] == 0

    return admin


@start_cluster(start=False)
def test_authorize_admin_command_allowed(
    policies,
    single_node: Cluster,
) -> None:
    """Test that an admin command allowed by the policy is executed."""
    configure_cluster_policy(single_node, policies["admin_full"])
    single_node.start(wait_ready=True)

    admin = connect_admin(single_node)
    assert HELP_RESPONSE in admin.send_admin("help")

    admin.stop()


@start_cluster(start=False)
def test_authorize_admin_command_denied(
    policies,
    single_node: Cluster,
) -> None:
    """Test that an admin command not allowed by the policy is not executed,
    and the admin session stays open."""
    configure_cluster_policy(single_node, policies["admin_connect_only"])
    single_node.start(wait_ready=True)

    admin = connect_admin(single_node)
    assert admin.send_admin("help") == NOT_AUTHORIZED_RESPONSE
    assert admin.send_admin("help") == NOT_AUTHORIZED_RESPONSE

    admin.stop()


@start_cluster(start=False)
def test_authorize_open_queue(
    policies,
    single_node: Cluster,
) -> None:
    """Test that a queue is opened only with the modes allowed by the
    policy."""
    configure_cluster_policy(single_node, policies["queue_read_only"])
    single_node.start(wait_ready=True)

    client = single_node.nodes()[0].create_client("client")
    uri_read_write = f"bmq://{tc.DOMAIN_PRIORITY}/{tc.TEST_QUEUE}-read-write"

    client.open(tc.URI_PRIORITY, flags=["read"], succeed=True)
    assert (
        client.open(tc.URI_PRIORITY_2, flags=["write,ack"], block=True)
        == Client.e_REFUSED
    )
    assert (
        client.open(uri_read_write, flags=["read,write"], block=True)
        == Client.e_REFUSED
    )

    client.stop()
