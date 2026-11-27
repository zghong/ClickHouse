"""
`zookeeper_load_balancing = least_loaded` spreads the clients over the Keepers with the fewest
connections and does so again after a Keeper was unreachable for one of the clients.

The three nodes form one ClickHouse Keeper cluster, which allows `mntr` by default, and run a
ClickHouse server each with `least_loaded` configured.
"""

import logging
import time

import pytest

import helpers.keeper_utils as keeper_utils
from helpers.cluster import ClickHouseCluster
from helpers.network import PartitionManager

cluster = ClickHouseCluster(__file__)
node1 = cluster.add_instance(
    "node1", main_configs=["configs/enable_keeper1.xml"], stay_alive=True
)
node2 = cluster.add_instance(
    "node2", main_configs=["configs/enable_keeper2.xml"], stay_alive=True
)
node3 = cluster.add_instance(
    "node3", main_configs=["configs/enable_keeper3.xml"], stay_alive=True
)
nodes = (node1, node2, node3)


@pytest.fixture(scope="module")
def started_cluster():
    try:
        cluster.start()
        keeper_utils.wait_nodes(cluster, list(nodes))
        yield cluster
    finally:
        cluster.shutdown()


def keeper_alive_connections(node):
    """`num_alive_connections` as reported by the Keeper of `node` through `mntr`, None while it is starting."""
    for line in keeper_utils.send_4lw_cmd(cluster, node, cmd="mntr").split("\n"):
        key, _, value = line.partition("\t")
        if key in ("num_alive_connections", "zk_num_alive_connections"):
            return int(value)
    return None


def keeper_index(client):
    """Index of the Keeper (as in `system.zookeeper_connection`) the client is connected to."""
    return int(client.query("select index from system.zookeeper_connection").strip())


def alive_connections_balanced():
    """Holds when every client is on a Keeper with the fewest connections."""
    loads = [keeper_alive_connections(node) for node in nodes]
    logging.debug("Alive connections per keeper: %s", loads)
    return None not in loads and max(loads) - min(loads) <= 1


def wait_for(predicate, timeout=60, what="condition"):
    """Polls `predicate` until it holds, fails with the last observed value otherwise."""
    deadline = time.time() + timeout
    last = None
    while time.time() < deadline:
        last = predicate()
        if last:
            return
        time.sleep(0.5)
    raise AssertionError(f"{what} not reached within {timeout}s, last: {last}")


def test_least_loaded_spreads_connections_evenly_after_failure(started_cluster):
    """The clients spread evenly, also after a Keeper was unreachable for one of them."""
    pm = PartitionManager()
    try:
        # `fallback_session_lifetime` is 0..1 s, so this converges fast.
        wait_for(alive_connections_balanced, what="balanced connections")

        # Cut node1 off from the Keeper it is connected to: it has to move to another Keeper.
        cut_off_keeper = nodes[keeper_index(node1)]
        pm.add_rule(
            {
                "instance": node1,
                "source": node1.ip_address,
                "destination": cluster.get_instance_ip(cut_off_keeper.name),
                "action": "REJECT --reject-with tcp-reset",
                "protocol": "tcp",
            }
        )
        wait_for(
            lambda: keeper_index(node1) != nodes.index(cut_off_keeper),
            what=f"{node1.name} left {cut_off_keeper.name}",
        )

        # Once the Keeper is reachable again the connections are spread evenly.
        pm.heal_all()
        wait_for(alive_connections_balanced, what="balanced connections")
    finally:
        pm.heal_all()
