import pytest

from helpers.client import QueryRuntimeException
from helpers.cluster import ClickHouseCluster


cluster = ClickHouseCluster(__file__)

nodes = [
    cluster.add_instance(
        f"node{index}",
        main_configs=["configs/remote_servers.xml"],
        macros={"shard": shard, "replica": replica},
        with_zookeeper=True,
    )
    for index, (shard, replica) in enumerate(
        [(1, 1), (1, 2), (2, 1), (2, 2)], start=1
    )
]


@pytest.fixture(scope="module")
def started_cluster():
    try:
        cluster.start()
        yield cluster
    finally:
        cluster.shutdown()


def create_tables(source, destination):
    nodes[0].query(
        f"""
        CREATE TABLE {source} ON CLUSTER test_cluster
        (value UInt32, partition UInt32)
        ENGINE = MergeTree
        PARTITION BY partition
        ORDER BY value
        """
    )
    nodes[0].query(
        f"""
        CREATE TABLE {destination} ON CLUSTER test_cluster
        (value UInt32, partition UInt32)
        ENGINE = ReplicatedMergeTree(
            '/clickhouse/tables/{{shard}}/{destination}', '{{replica}}')
        PARTITION BY partition
        ORDER BY value
        """
    )


def insert_local_source_data(source):
    for value, node in enumerate(nodes, start=1):
        node.query(f"INSERT INTO {source} VALUES ({value}, 1)")


def sync_replicas(table):
    for node in nodes:
        node.query(f"SYSTEM SYNC REPLICA {table}")


def test_attach_partition_from_non_replicated_table_runs_on_every_replica(
    started_cluster,
):
    source = "source_attach"
    destination = "destination_attach"
    create_tables(source, destination)
    insert_local_source_data(source)

    nodes[0].query(
        f"ALTER TABLE {destination} ON CLUSTER test_cluster "
        f"ATTACH PARTITION 1 FROM {source}"
    )
    sync_replicas(destination)

    assert nodes[0].query(f"SELECT value FROM {destination} ORDER BY value") == "1\n2\n"
    assert nodes[1].query(f"SELECT value FROM {destination} ORDER BY value") == "1\n2\n"
    assert nodes[2].query(f"SELECT value FROM {destination} ORDER BY value") == "3\n4\n"
    assert nodes[3].query(f"SELECT value FROM {destination} ORDER BY value") == "3\n4\n"


def test_replace_partition_from_non_replicated_table_is_rejected(started_cluster):
    source = "source_replace"
    destination = "destination_replace"
    create_tables(source, destination)
    insert_local_source_data(source)

    nodes[0].query(f"INSERT INTO {destination} VALUES (100, 1)")
    nodes[2].query(f"INSERT INTO {destination} VALUES (200, 1)")
    sync_replicas(destination)

    with pytest.raises(
        QueryRuntimeException,
        match="cannot be executed `ON CLUSTER`.*source table is not replicated",
    ):
        nodes[0].query(
            f"ALTER TABLE {destination} ON CLUSTER test_cluster "
            f"REPLACE PARTITION 1 FROM {source}"
        )

    assert nodes[0].query(f"SELECT value FROM {destination}") == "100\n"
    assert nodes[1].query(f"SELECT value FROM {destination}") == "100\n"
    assert nodes[2].query(f"SELECT value FROM {destination}") == "200\n"
    assert nodes[3].query(f"SELECT value FROM {destination}") == "200\n"
