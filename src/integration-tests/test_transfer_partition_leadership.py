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
Hand a partition's primaryship to another node while a producer and a
consumer are attached to the current primary, and verify the queue keeps
working across the demotion.

The node that gives up primaryship must convert its local queue to a remote
one and buffer, rather than fail, whatever arrives before the new primary is
reachable.  Its handles survive the change, so everything derived from them
has to survive too: the aggregated handle parameters the reopen asks the new
primary for, and the routing -- consumer priorities and subscriptions -- that
the replaced queue engine rebuilds from those handles.  Legacy cannot move
primaryship at all -- the command is rejected outright -- so these run on
'fsm_multi_cluster' only.
"""

import re

import blazingmq.dev.it.testconstants as tc
from blazingmq.dev.it.fixtures import (
    Cluster,
    tweak,
)
from blazingmq.dev.it.process.client import Client
from blazingmq.dev.it.util import wait_until


def _int_property(name, value):
    return [{"name": name, "value": str(value), "type": "E_INT"}]


def _place_queue(cluster: Cluster, uri):
    """
    Create the queue and return the node that is primary for its partition,
    along with that partition's id.  The queue has to exist before its
    partition has a primary to move.
    """
    leader = cluster.last_known_leader
    probe = leader.create_client("probe")
    probe.open(uri, flags=["write,ack"], succeed=True)
    primary = leader.wait_queue_primary(uri)
    partition_id = leader.queue_partition_id(uri)
    probe.stop_session(block=True)

    return primary, partition_id


def _move_primary(cluster: Cluster, uri, primary, partition_id, target=None, expect=()):
    """
    Hand primaryship of `partition_id` to the specified `target`, or to some
    other node if none is named, and return the new primary.

    The optionally specified `expect` names substrings the ex-primary must
    log, in any order.
    """
    if target is None:
        target = next(node for node in cluster.nodes() if node != primary)
    assert target != primary

    # Sent without waiting for the reply: waiting reads the ex-primary's
    # output forward to the command's completion line, past everything checked
    # below.
    primary.transfer_leadership(target, partition_id=partition_id)

    # Primaryship really moved, and to the node we named.
    leader = cluster.last_known_leader
    assert wait_until(lambda: leader.wait_queue_primary(uri) == target, 20)
    assert leader.wait_queue_primary(uri) == target

    # 'converting to remote': the ex-primary keeps the queue and its storage,
    # and turns it into a remote one addressed at the new primary.
    # 'processed successfully': the command itself; a rejected transfer logs
    # 'Error processing command' instead and this times out.
    #
    # All in one scan, because the admin thread logs the command and the queue
    # thread logs the conversion, so their order in the output is not fixed.
    patterns = [re.escape(substr) for substr in expect] + [
        re.escape("converting to remote"),
        r"TRANSFER_LEADERSHIP.*processed successfully",
    ]
    results = primary.capture_n(patterns, timeout=20)
    assert all(results), [p for p, r in zip(patterns, results) if r is None]

    return target


def test_transfer_partition_leadership(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    uri = domain_urls.uri_priority
    primary, partition_id = _place_queue(fsm_multi_cluster, uri)

    # Attach both clients to the primary itself: their traffic then goes
    # through the very queue that converts, which is what this exercises.
    producer = primary.create_client("producer")
    producer.open(uri, flags=["write", "ack"], succeed=True)

    consumer = primary.create_client("consumer")
    consumer.open(uri, flags=["read"], succeed=True)

    producer.post(uri, payload=["before"], wait_ack=True, succeed=True)
    consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 1, 5)

    _move_primary(fsm_multi_cluster, uri, primary, partition_id)

    # The point of the exercise: a PUT the ex-primary accepts after the
    # demotion is buffered and relayed upstream, not NACKed, and comes back
    # as a PUSH to a consumer still attached to that same node.
    producer.post(uri, payload=["after"], wait_ack=True, succeed=True)

    assert consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 2, 10)

    payloads = [msg.payload for msg in consumer.list(uri, block=True)]
    assert payloads == ["before", "after"]

    # Both are confirmable through the converted queue.
    assert consumer.confirm(uri, "*", block=True) == Client.e_SUCCESS
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 0, 10)


def test_transfer_preserves_consumer_priority(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    Two consumers of different priority on the node that gets demoted.  The
    replacement engine builds each App's routing from the handles, so the
    priority selection has to come out the same: the high-priority consumer
    keeps getting everything and the low-priority one keeps getting nothing.
    An engine left with empty routing would fail this by delivering to
    neither.
    """
    uri = domain_urls.uri_priority
    primary, partition_id = _place_queue(fsm_multi_cluster, uri)

    producer = primary.create_client("producer")
    producer.open(uri, flags=["write", "ack"], succeed=True)

    high = primary.create_client("high")
    high.open(uri, flags=["read"], consumer_priority=2, succeed=True)

    low = primary.create_client("low")
    low.open(uri, flags=["read"], consumer_priority=1, succeed=True)

    producer.post(uri, payload=["before"], wait_ack=True, succeed=True)
    assert high.wait_push_event()
    assert wait_until(lambda: len(high.list(uri, block=True)) == 1, 5)
    assert len(low.list(uri, block=True)) == 0

    _move_primary(fsm_multi_cluster, uri, primary, partition_id)

    producer.post(uri, payload=["after"], wait_ack=True, succeed=True)
    assert high.wait_push_event()
    assert wait_until(lambda: len(high.list(uri, block=True)) == 2, 10)

    assert [msg.payload for msg in high.list(uri, block=True)] == [
        "before",
        "after",
    ]
    assert len(low.list(uri, block=True)) == 0


def _relayed_transfer(cluster: Cluster, uri, pick_target):
    """
    Run a leadership transfer with the clients attached to a replica rather
    than to the primary, so the primary's only handles are the cluster-member
    ones that replica opened on it.  `pick_target` chooses the new primary
    given (primary, relay, nodes).
    """
    primary, partition_id = _place_queue(cluster, uri)

    relay = next(node for node in cluster.nodes() if node != primary)

    producer = relay.create_client("producer")
    producer.open(uri, flags=["write", "ack"], succeed=True)

    consumer = relay.create_client("consumer")
    consumer.open(uri, flags=["read"], succeed=True)

    producer.post(uri, payload=["before"], wait_ack=True, succeed=True)
    consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 1, 5)

    target = pick_target(primary, relay, cluster.nodes())

    # The ex-primary lets go of the handles the replica opened on it -- that
    # replica reopens against the new primary itself -- and it does so before
    # converting, so the conversion finds no handles left to rebuild from.
    _move_primary(
        cluster,
        uri,
        primary,
        partition_id,
        target,
        expect=["dropping the handle it opened on"],
    )

    # And therefore it does not reopen the queue upstream on the replica's
    # behalf.  A reopen here would make it a subscriber at the new primary
    # with nothing downstream of it, and double-count the replica's reader.
    assert not primary.outputs_substr("Sent ReopenQueue request", timeout=5)

    producer.post(uri, payload=["after"], wait_ack=True, succeed=True)

    assert consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 2, 10)

    # Exactly two, in order: no message re-appended by way of the ex-primary
    # relaying what the replica also retransmitted.
    payloads = [msg.payload for msg in consumer.list(uri, block=True)]
    assert payloads == ["before", "after"]

    assert consumer.confirm(uri, "*", block=True) == Client.e_SUCCESS
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 0, 10)


def test_transfer_relayed_traffic_to_third_node(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    Clients on a replica, primaryship moved to a node that is neither.  The
    ex-primary leaves the data route entirely and should keep nothing.
    """
    _relayed_transfer(
        fsm_multi_cluster,
        domain_urls.uri_priority,
        lambda primary, relay, nodes: next(
            node for node in nodes if node != primary and node != relay
        ),
    )


def test_transfer_relayed_traffic_to_the_relay(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    Clients on a replica, primaryship moved to that same replica.  The
    ex-primary's upstream becomes one of its own downstreams, so anything it
    kept for that downstream would be relayed straight back to it.
    """
    _relayed_transfer(
        fsm_multi_cluster,
        domain_urls.uri_priority,
        lambda primary, relay, nodes: relay,
    )


@tweak.broker.app_config.configure_stream(True)
@tweak.broker.app_config.advertise_subscriptions(True)
def test_transfer_preserves_subscriptions(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    A consumer with an expression subscription on the node that gets demoted.
    The replacement engine rebuilds the subscription from the handle and
    advertises it to the new primary, so the same filtering has to hold after
    the move: matching messages are delivered, non-matching ones are not.
    """
    uri = domain_urls.uri_priority
    primary, partition_id = _place_queue(fsm_multi_cluster, uri)

    producer = primary.create_client("producer")
    producer.open(uri, flags=["write", "ack"], succeed=True)

    consumer = primary.create_client("consumer")
    consumer.open(
        uri,
        flags=["read"],
        subscriptions=[{"correlationId": 1, "expression": "x >= 100"}],
        succeed=True,
    )

    # Posted first and filtered out, so its arrival would show up as an extra
    # message ahead of the one that does match.
    producer.post(
        uri,
        payload=["no-before"],
        messageProperties=_int_property("x", 1),
        wait_ack=True,
        succeed=True,
    )
    producer.post(
        uri,
        payload=["yes-before"],
        messageProperties=_int_property("x", 200),
        wait_ack=True,
        succeed=True,
    )

    assert consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 1, 5)
    assert [msg.payload for msg in consumer.list(uri, block=True)] == ["yes-before"]

    _move_primary(fsm_multi_cluster, uri, primary, partition_id)

    producer.post(
        uri,
        payload=["no-after"],
        messageProperties=_int_property("x", 2),
        wait_ack=True,
        succeed=True,
    )
    producer.post(
        uri,
        payload=["yes-after"],
        messageProperties=_int_property("x", 300),
        wait_ack=True,
        succeed=True,
    )

    assert consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri, block=True)) == 2, 10)
    assert [msg.payload for msg in consumer.list(uri, block=True)] == [
        "yes-before",
        "yes-after",
    ]


def test_transfer_fanout_readers_of_different_apps(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    Two clients on the node that gets demoted read different appIds of a
    fanout queue.  Each client numbers its substreams from 1, and the queue
    numbers its appIds from 1 in the order of the first opens, so:

    - 'writer' writes and reads 'foo': one handle with the producer's default
      substream (id 0) and 'foo' (upstream subQueueId 1).
    - 'reader' opens 'bar' first: downstream subId 1, upstream subQueueId 2.

    The conversion to remote rebuilds the Apps from the handles, and the reopen
    to the new primary has to advertise each appId under its upstream
    subQueueId.  Both readers keep receiving across the move.
    """
    du = domain_urls
    uri = du.uri_fanout
    primary, partition_id = _place_queue(fsm_multi_cluster, uri)

    writer = primary.create_client("writer")
    writer.open(uri, flags=["write", "ack"], succeed=True)
    writer.open(du.uri_fanout_foo, flags=["read"], succeed=True)

    reader = primary.create_client("reader")
    reader.open(du.uri_fanout_bar, flags=["read"], succeed=True)

    writer.post(uri, payload=["before"], wait_ack=True, succeed=True)

    readers = [(writer, du.uri_fanout_foo), (reader, du.uri_fanout_bar)]
    for client, app_uri in readers:
        assert wait_until(lambda: len(client.list(app_uri, block=True)) == 1, 5)

    _move_primary(fsm_multi_cluster, uri, primary, partition_id)

    writer.post(uri, payload=["after"], wait_ack=True, succeed=True)

    for client, app_uri in readers:
        assert wait_until(lambda: len(client.list(app_uri, block=True)) == 2, 10)
        payloads = [msg.payload for msg in client.list(app_uri, block=True)]
        assert payloads == ["before", "after"]


def _num_parked_contexts(node, uri):
    """
    Return the 'nbContext' that 'QUEUEHELPER' on the specified `node` prints
    for the queue `uri` (its 'QueueLiveState::d_pending'), or 0 if the queue
    is not listed.
    """
    admin = node.open_admin_client()
    res = admin.send_admin(f"CLUSTERS CLUSTER {node.cluster_name} QUEUEHELPER")
    assert isinstance(res, str)
    m = re.search(
        rf"^\s*{re.escape(uri)}\s*$.*?nbContext\.*:\s*(\d+)",
        res,
        re.MULTILINE | re.DOTALL,
    )
    return int(m.group(1)) if m else 0


def test_parked_peer_open_relayed_after_demotion(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    An open from a replica that the primary parks, then primaryship moves.

    The primary P1 parks the open because its own domain config has an App
    the CSL lacks ('createQueue' waits for the CSL leader to reconcile, and
    only the CSL leader reconciles).  After P1 hands primaryship to P2, the
    replica R cancels its open to P1 and sends it to P2 after the reopen.  P1
    forwards the parked open to P2, then rolls back R's handle and refuses R
    in 'onGetQueueHandleDispatched' (self is not the primary).
    """
    cluster = fsm_multi_cluster
    du = domain_urls
    uri = du.uri_fanout
    uri_foo = du.uri_fanout_foo

    p1, partition_id = _place_queue(cluster, uri)

    # A CSL leader reconciles the App mismatch below, so P1 must not be it.
    leader = cluster.last_known_leader
    if p1 == leader:
        target = next(node for node in cluster.nodes() if node != leader)
        p1 = _move_primary(cluster, uri, p1, partition_id, target)

    # R is the proxy's upstream; a proxy in the other data center has a
    # replica as its upstream.  The proxy connects to the cluster, and logs
    # its active node, only once a queue is opened through it.
    proxy = cluster.proxies(near=p1, invert=True)[0]
    probe = proxy.create_client("probe")
    probe.open(uri, flags=["write,ack"], succeed=True)
    r = cluster.process(proxy.get_active_node())
    assert r != p1

    # Closed before the open below: with a handle left on R, R's
    # 'restoreState' would reopen the queue while that open is in flight.
    probe.stop_session(block=True)

    p2 = next(node for node in cluster.nodes() if node not in (p1, r))

    # Give P1 alone an extra App.  The files change on every node, but only
    # P1 reloads them.
    fanout = cluster.config.domains[du.domain_fanout].definition.parameters.mode
    app_ids = list(fanout.fanout.app_ids)  # type: ignore
    fanout.fanout.app_ids = app_ids + ["quux"]  # type: ignore
    try:
        cluster.reconfigure_domain(du.domain_fanout, write_only=True)
        # P1 loads the config, then the command waits for the App set to
        # reach storage and fails: only the CSL leader proposes it.
        assert p1.reconfigure_domain(du.domain_fanout, succeed=False) != 0
    finally:
        fanout.fanout.app_ids = app_ids  # type: ignore
        cluster.reconfigure_domain(du.domain_fanout, write_only=True)

    consumer = proxy.create_client("consumer")
    consumer.open(uri_foo, flags=["read"], block=False)

    # P1 holds R's open in 'd_pending'.
    assert wait_until(lambda: _num_parked_contexts(p1, uri) >= 1, 20)

    p1.transfer_leadership(p2, partition_id=partition_id)
    assert wait_until(lambda: leader.wait_queue_primary(uri) == p2, 20)

    # R takes the answer from P2.  Matched on the App URI: the probe open
    # above was for the queue URI.
    assert r.outputs_regex(
        rf"on OpenQueueResponse from \[{p2.name},.*{re.escape(uri_foo)}", 20
    )

    assert consumer.outputs_regex(
        rf"<--.*openQueue.*uri = {re.escape(uri_foo)}.*\(0\)", 20
    )

    # P1 forwards the parked open to P2, then rolls back R's handle.
    assert wait_until(lambda: _num_parked_contexts(p1, uri) == 0, 20)
    assert p1.outputs_regex(
        rf"on OpenQueueResponse from \[{p2.name},.*{re.escape(uri_foo)}", 20
    )
    assert p1.outputs_regex(
        r"Rolling back open-queue result for request:.*"
        r"because self is not the primary",
        20,
    )


def test_parked_peer_reopen_refused_after_demotion(
    fsm_multi_cluster: Cluster, domain_urls: tc.DomainUrls
):
    """
    A reopen from a replica that the primary parks, then primaryship moves.

    The replica R has a consumer attached through a proxy.  Primaryship moves
    from P2 to P1, and R reopens the queue on P1.  P1 parks the reopen
    because its own domain config has an App the CSL lacks (as in
    'test_parked_peer_open_relayed_after_demotion').  Primaryship then moves
    back to P2.  P1 forwards the parked reopen to P2, then rolls back R's
    handle and refuses R with 'e_NOT_PRIMARY'.  R does not mark the subStream
    'k_FAILED' (no QUEUE_REOPEN_FAILURE alarm); R reopens the queue on P2,
    and the consumer keeps receiving.
    """
    cluster = fsm_multi_cluster
    du = domain_urls
    uri = du.uri_fanout
    uri_foo = du.uri_fanout_foo

    p2, partition_id = _place_queue(cluster, uri)
    leader = cluster.last_known_leader

    # R is the proxy's upstream; a proxy in the other data center has a
    # replica as its upstream.  The consumer stays attached: its handle is
    # what R reopens.
    proxy = cluster.proxies(near=p2, invert=True)[0]
    consumer = proxy.create_client("consumer")
    consumer.open(uri_foo, flags=["read"], succeed=True)
    r = cluster.process(proxy.get_active_node())
    assert r != p2

    # A CSL leader reconciles the App mismatch below, so P1 must not be it.
    candidates = [n for n in cluster.nodes() if n not in (r, leader, p2)]
    assert candidates
    p1 = candidates[0]

    # Give P1 alone an extra App.  The files change on every node, but only
    # P1 reloads them.
    fanout = cluster.config.domains[du.domain_fanout].definition.parameters.mode
    app_ids = list(fanout.fanout.app_ids)  # type: ignore
    fanout.fanout.app_ids = app_ids + ["quux"]  # type: ignore
    try:
        cluster.reconfigure_domain(du.domain_fanout, write_only=True)
        # P1 has no queue of this domain loaded, so the command does not wait
        # for the App set to reach storage, and succeeds once P1 has loaded
        # the config.
        assert p1.reconfigure_domain(du.domain_fanout, succeed=True) == 0
    finally:
        fanout.fanout.app_ids = app_ids  # type: ignore
        cluster.reconfigure_domain(du.domain_fanout, write_only=True)

    # R reopens the queue on P1, and P1 holds the reopen in 'd_pending'.
    p2.transfer_leadership(p1, partition_id=partition_id)
    assert wait_until(lambda: leader.wait_queue_primary(uri) == p1, 20)
    assert wait_until(lambda: _num_parked_contexts(p1, uri) >= 1, 20)

    # Only what P1 and P2 log from here on counts below.
    p1.drain()
    p2.drain()

    p1.transfer_leadership(p2, partition_id=partition_id)
    assert wait_until(lambda: leader.wait_queue_primary(uri) == p2, 20)

    # R reopens the queue on P2 itself.
    assert p2.outputs_regex(
        rf"Received openQueueRequest from '{r.name}'.*{re.escape(uri)}"
        r".*appId = \"foo\"",
        20,
    )

    # P1 forwards the parked reopen to P2, then rolls back R's handle.
    assert wait_until(lambda: _num_parked_contexts(p1, uri) == 0, 20)
    assert p1.outputs_regex(
        rf"on OpenQueueResponse from \[{p2.name},.*{re.escape(uri)}", 20
    )
    assert p1.outputs_regex(
        r"Rolling back open-queue result for request:.*"
        r"because self is not the primary",
        20,
    )

    # The refusal does not fail R's subStream.
    assert not r.outputs_substr("QUEUE_REOPEN_FAILURE", 5)

    # The consumer keeps receiving through R.
    producer = p2.create_client("producer")
    producer.open(uri, flags=["write", "ack"], succeed=True)
    producer.post(uri, payload=["after"], wait_ack=True, succeed=True)

    assert consumer.wait_push_event()
    assert wait_until(lambda: len(consumer.list(uri_foo, block=True)) == 1, 10)
