#!/usr/bin/env bash
# Tags: no-fasttest
CUR_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
# shellcheck source=../shell_config.sh
. "$CUR_DIR"/../shell_config.sh

db="${CLICKHOUSE_DATABASE}_05404"
$CLICKHOUSE_CLIENT -q "drop database if exists $db;"
$CLICKHOUSE_CLIENT -q "create database $db;"
$CLICKHOUSE_CLIENT -q "
    create table $db.src (x UInt32) engine Memory;
    insert into $db.src values (1);
    create materialized view $db.mv refresh every 1 hour (x UInt32) engine Memory as select x from $db.src;
"

# SYNC modifier waits for the refresh to complete: the data is visible right after the query returns.
$CLICKHOUSE_CLIENT -q "system refresh view $db.mv sync;"
echo "sync refresh:"
$CLICKHOUSE_CLIENT -q "select count() from $db.mv;"

# Without SYNC, the refresh is asynchronous: the command returns immediately.
$CLICKHOUSE_CLIENT -q "insert into $db.src values (2);"
$CLICKHOUSE_CLIENT -q "system refresh view $db.mv;"
echo "async refresh ok: $?"

# SYNC on a view whose refresh fails: the exception is reported by the query itself.
$CLICKHOUSE_CLIENT -q "alter table $db.mv modify query select throwIf(true) as x from $db.src;"
$CLICKHOUSE_CLIENT -q "system refresh view $db.mv sync;" 2>&1 | grep -o -m1 "REFRESH_FAILED"

# CLEANUP
$CLICKHOUSE_CLIENT -q "drop database $db;"
