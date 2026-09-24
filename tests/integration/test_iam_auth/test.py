"""The Hanzo IAM user directory end to end: tokens from a stand-in issuer, the Hanzo rules,
and the o11y roles and event.* row policies (hanzoai/o11y deploy/datastore/migrations/0005_iam_roles.sql).
"""

import os
import shlex
import typing
import urllib.parse

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.test_tools import wait_condition

cluster = ClickHouseCluster(__file__)
instance = cluster.add_instance("node", main_configs=["configs/iam.xml"])
SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))

# The statements of 0005_iam_roles.sql, over a two-column event.fact.
SCHEMA = [
    "CREATE DATABASE IF NOT EXISTS event",
    "CREATE TABLE IF NOT EXISTS event.fact (org LowCardinality(String), id String) ENGINE = MergeTree ORDER BY (org, id)",
    "CREATE TABLE IF NOT EXISTS event.sample (org LowCardinality(String), value Float64) ENGINE = MergeTree ORDER BY org",
    "CREATE ROLE IF NOT EXISTS tenant",
    "CREATE ROLE IF NOT EXISTS reader",
    "CREATE ROLE IF NOT EXISTS writer",
    "CREATE ROLE IF NOT EXISTS sink",
    "CREATE ROLE IF NOT EXISTS superadmin",
    "GRANT SELECT ON event.* TO reader",
    "GRANT INSERT ON event.* TO writer",
    "GRANT INSERT ON event.fact TO sink",
    "GRANT ALL ON *.* TO superadmin WITH GRANT OPTION",
    "CREATE ROW POLICY OR REPLACE tenant ON event.* USING org = currentOrg() AS PERMISSIVE TO tenant",
    "CREATE ROW POLICY OR REPLACE superadmin ON event.* USING 1 AS PERMISSIVE TO superadmin",
]


def token(**claims: str) -> str:
    query = urllib.parse.urlencode(claims)
    return instance.exec_in_container(["curl", "-sf", f"http://localhost:8000/token?{query}"])


def http(sql: str, bearer: str, extra: str = "") -> typing.Tuple[str, str]:
    """(status code, body) of a query over HTTP with `Authorization: Bearer`."""
    command = (
        "curl -s -w '\\n%{http_code}' -H "
        + shlex.quote(f"Authorization: Bearer {bearer}")
        + " --data-binary "
        + shlex.quote(sql)
        + " "
        + shlex.quote(f"http://localhost:8123/{extra}")
    )
    out = instance.exec_in_container(["bash", "-c", command])
    body, _, code = out.rpartition("\n")
    return code, body


def native(sql: str, jwt: str) -> str:
    """A query over the native protocol, the client logging in with `--jwt`."""
    return instance.exec_in_container(
        ["bash", "-c", f"/usr/bin/clickhouse client --jwt {shlex.quote(jwt)} --query {shlex.quote(sql)}"]
    )


@pytest.fixture(scope="module")
def started_cluster() -> typing.Generator[ClickHouseCluster, None, None]:
    try:
        cluster.start()
        instance.copy_file_to_container(os.path.join(SCRIPT_DIR, "iam_server.py"), "/iam_server.py")
        instance.exec_in_container(
            ["bash", "-c", "python3 /iam_server.py > /var/log/clickhouse-server/iam_server.log 2>&1"],
            detach=True,
            user="root",
        )
        wait_condition(
            lambda: instance.exec_in_container(["curl", "-s", "http://localhost:8000/health"], nothrow=True),
            lambda response: response == "OK",
            max_attempts=40,
            delay=0.5,
        )
        for statement in SCHEMA:
            instance.query(statement)
        instance.query("INSERT INTO event.fact VALUES ('acme', 'a1'), ('acme', 'a2'), ('zoo', 'z1'), ('', 'none')")
        yield cluster
    finally:
        cluster.shutdown()


def test_person_sees_only_their_org(started_cluster):
    code, body = http("SELECT org, count() FROM event.fact GROUP BY org ORDER BY org FORMAT TSV", token(sub="acme/alice", owner="acme"))
    assert code == "200", body
    assert body == "acme\t2\n"

    code, body = http("SELECT org, count() FROM event.fact GROUP BY org ORDER BY org FORMAT TSV", token(sub="zoo/bob", owner="zoo"))
    assert code == "200", body
    assert body == "zoo\t1\n"


def test_token_without_org_sees_nothing(started_cluster):
    code, body = http("SELECT count() FROM event.fact", token(sub="acme/carol"))
    assert code == "200", body
    assert body == "0\n"


def test_superadmin_sees_every_org(started_cluster):
    code, body = http("SELECT count() FROM event.fact", token(sub="admin/z", owner="admin"))
    assert code == "200", body
    assert body == "4\n"


def test_identity_is_the_token(started_cluster):
    code, body = http("SELECT currentUser(), currentOrg(), arraySort(currentRoles()) FORMAT TSV", token(sub="acme/alice", owner="acme"))
    assert code == "200", body
    assert body == "acme/alice\tacme\t['reader','tenant']\n"

    code, body = http("SELECT currentOrg() IS NULL", token(sub="acme/carol"))
    assert body == "1\n"

    # The ephemeral user can be shown; it has no stored credential to show.
    code, body = http("SHOW CREATE USER `acme/alice`", token(sub="admin/z", owner="admin"))
    assert code == "200", body
    assert "IDENTIFIED WITH jwt" in body


def test_sink_writes_event_fact_only(started_cluster):
    sink = token(sub="admin/hanzo-cloud", owner="hanzo", azp="hanzo-cloud", type="application")

    code, body = http("INSERT INTO event.fact VALUES ('hanzo', 'h1')", sink)
    assert code == "200", body

    code, body = http("SELECT count() FROM event.fact", sink)
    assert code != "200" and "ACCESS_DENIED" in body, body

    code, body = http("INSERT INTO event.sample VALUES ('hanzo', 1)", sink)
    assert code != "200" and "ACCESS_DENIED" in body, body

    # A person signed in through the sink's application is a reader, not the sink.
    human = token(sub="hanzo/dan", owner="hanzo", azp="hanzo-cloud")
    code, body = http("INSERT INTO event.fact VALUES ('hanzo', 'h2')", human)
    assert code != "200" and "ACCESS_DENIED" in body, body

    instance.query("DELETE FROM event.fact WHERE id = 'h1'")


def test_rejected_tokens(started_cluster):
    for bad in [
        token(sub="acme/alice", owner="acme", aud="console"),
        token(sub="acme/alice", owner="acme", exp_in="-3600"),
        token(sub="acme/alice", owner="acme", kid="cert-unknown"),
        token(sub="acme/alice", owner="acme", iss="http://evil.test"),
        token(sub="acme/alice", owner="acme")[:-4] + "AAAA",
        "not-a-token",
    ]:
        code, body = http("SELECT 1", bad)
        assert code == "516" or "AUTHENTICATION_FAILED" in body, body


def test_bearer_does_not_mix_with_a_password(started_cluster):
    code, body = http("SELECT currentUser()", token(sub="acme/alice", owner="acme"), "?user=default")
    assert code != "200" and "not allowed to use" in body, body


def test_native_protocol_jwt(started_cluster):
    assert native("SELECT currentUser(), currentOrg() FORMAT TSV", token(sub="zoo/bob", owner="zoo")) == "zoo/bob\tzoo\n"
    assert native("SELECT count() FROM event.fact", token(sub="zoo/bob", owner="zoo")) == "1\n"
