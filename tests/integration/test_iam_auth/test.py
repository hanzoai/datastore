"""The Hanzo IAM user directory end to end: tokens from a stand-in issuer, the Hanzo rules and
bootstrap roles, and the event-plane schema (hanzoai/o11y deploy/datastore/migrations/0005_iam_roles.sql)
applied by the schema's owning application under its own token, with no password anywhere.
"""

import os
import shlex
import typing
import urllib.parse

import pytest

from helpers.cluster import ClickHouseCluster
from helpers.test_tools import wait_condition

cluster = ClickHouseCluster(__file__)
instance = cluster.add_instance(
    "node",
    main_configs=["configs/iam.xml"],
    # The image's own bootstrap roles, not a copy of them.
    user_configs=["../../../docker/server/datastore-iam-roles.xml"],
)
SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))

# The event plane, then the statements of 0005_iam_roles.sql, each run as the o11y application.
MIGRATION = [
    "CREATE DATABASE IF NOT EXISTS event",
    "CREATE TABLE IF NOT EXISTS event.fact (org LowCardinality(String), id String) ENGINE = MergeTree ORDER BY (org, id)",
    "CREATE TABLE IF NOT EXISTS event.sample (org LowCardinality(String), value Float64) ENGINE = MergeTree ORDER BY org",
    "CREATE ROLE IF NOT EXISTS tenant",
    "CREATE ROLE IF NOT EXISTS reader",
    "CREATE ROLE IF NOT EXISTS writer",
    "CREATE ROLE IF NOT EXISTS sink",
    "GRANT SELECT ON event.* TO reader",
    "GRANT INSERT ON event.* TO writer",
    "GRANT INSERT ON event.fact TO sink",
    "CREATE ROW POLICY OR REPLACE tenant ON event.* USING org = currentOrg() AS PERMISSIVE TO tenant",
    "CREATE ROW POLICY OR REPLACE superadmin ON event.* USING 1 AS PERMISSIVE TO superadmin",
    "CREATE ROW POLICY OR REPLACE schema ON event.* USING 1 AS PERMISSIVE TO schema",
    """SELECT throwIf(
        (SELECT count() FROM system.roles
          WHERE name IN ('tenant', 'reader', 'writer', 'sink', 'schema', 'superadmin')) != 6
     OR (SELECT count() FROM system.row_policies
          WHERE database = 'event' AND table = ''
            AND ((short_name = 'tenant' AND select_filter = 'org = currentOrg()' AND apply_to_list = ['tenant'])
              OR (short_name = 'superadmin' AND select_filter = '1' AND apply_to_list = ['superadmin'])
              OR (short_name = 'schema' AND select_filter = '1' AND apply_to_list = ['schema']))) != 3,
        'The IAM roles or the event.* row policies are not as this file declares them.') AS ok""",
]


def token(**claims: str) -> str:
    query = urllib.parse.urlencode(claims)
    return instance.exec_in_container(["curl", "-sf", f"http://localhost:8000/token?{query}"])


def person(sub: str, orgs: str, **claims: str) -> str:
    return token(sub=sub, orgs=orgs, **claims)


def program(application: str, **claims: str) -> str:
    return token(sub=f"admin/{application}", owner="hanzo", azp=application, type="application", **claims)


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


def ok(sql: str, bearer: str) -> str:
    code, body = http(sql, bearer)
    assert code == "200", f"{sql}: {body}"
    return body


def denied(sql: str, bearer: str) -> str:
    code, body = http(sql, bearer)
    assert code != "200", f"{sql} was allowed: {body}"
    return body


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
        # The schema's owner applies its own migration as its own identity.
        schema = program("hanzo-o11y")
        for statement in MIGRATION:
            ok(statement, schema)
        ok("INSERT INTO event.fact VALUES ('acme', 'a1'), ('acme', 'a2'), ('zoo', 'z1'), ('', 'none')", schema)
        yield cluster
    finally:
        cluster.shutdown()


def test_person_sees_only_their_home_org(started_cluster):
    by_org = "SELECT org, count() FROM event.fact GROUP BY org ORDER BY org FORMAT TSV"
    assert ok(by_org, person("acme/alice", "acme")) == "acme\t2\n"
    assert ok(by_org, person("zoo/bob", "zoo,acme")) == "zoo\t1\n"


def test_owner_decides_nothing(started_cluster):
    # Signing in through an application the admin org owns, under the admin org's key: the tenant is
    # still the home org, and it is no SuperAdmin.
    bearer = person("acme/alice", "acme", owner="admin", kid="cert-admin")
    assert ok("SELECT count() FROM event.fact", bearer) == "2\n"
    assert ok("SELECT currentOrg(), has(currentRoles(), 'superadmin') FORMAT TSV", bearer) == "acme\t0\n"


def test_token_without_memberships_reads_nothing(started_cluster):
    # No membership set: no org, and not a person, so not even a reader.
    bearer = token(sub="acme/carol", owner="acme")
    assert ok("SELECT currentOrg() IS NULL, arraySort(currentRoles()) FORMAT TSV", bearer) == "1\t['tenant']\n"
    assert "ACCESS_DENIED" in denied("SELECT count() FROM event.fact", bearer)


def test_superadmin_is_home_admin_under_the_admin_key(started_cluster):
    assert ok("SELECT count() FROM event.fact", person("admin/z", "admin", kid="cert-admin")) == "4\n"
    # The same claims under another org's key are an ordinary admin-org person: no rows but admin's.
    assert ok("SELECT count() FROM event.fact", person("admin/z", "admin", kid="cert-hanzo")) == "0\n"
    # An admin membership next to a brand home org is not SuperAdmin either.
    assert ok("SELECT count() FROM event.fact", person("hanzo/z", "hanzo,admin", kid="cert-admin")) == "0\n"


def test_identity_is_the_token(started_cluster):
    body = ok("SELECT currentUser(), currentOrg(), arraySort(currentRoles()) FORMAT TSV", person("acme/alice", "acme"))
    assert body == "acme/alice\tacme\t['reader','tenant']\n"
    # The ephemeral user can be shown; it has no stored credential to show.
    assert "IDENTIFIED WITH jwt" in ok("SHOW CREATE USER `acme/alice`", person("admin/z", "admin", kid="cert-admin"))


def test_sink_writes_event_fact_only(started_cluster):
    sink = program("hanzo-cloud")
    ok("INSERT INTO event.fact VALUES ('hanzo', 'h1')", sink)
    assert "ACCESS_DENIED" in denied("SELECT count() FROM event.fact", sink)
    assert "ACCESS_DENIED" in denied("INSERT INTO event.sample VALUES ('hanzo', 1)", sink)
    # A person signed in through the sink's application is a reader, not the sink.
    assert "ACCESS_DENIED" in denied("INSERT INTO event.fact VALUES ('hanzo', 'h2')", person("hanzo/dan", "hanzo", azp="hanzo-cloud"))
    ok("DELETE FROM event.fact WHERE id = 'h1'", program("hanzo-o11y"))


def test_schema_role_is_scoped_to_its_database(started_cluster):
    schema = program("hanzo-o11y")
    # Its own plane, every row: a migration that backfills must see them all.
    assert ok("SELECT count() FROM event.fact", schema) == "4\n"
    # Nothing outside it, and no role it does not own.
    assert "ACCESS_DENIED" in denied("CREATE TABLE default.escape (x UInt8) ENGINE = Memory", schema)
    assert "ACCESS_DENIED" in denied("CREATE ROLE intruder", schema)
    assert "ACCESS_DENIED" in denied("GRANT superadmin TO reader", schema)
    assert "ACCESS_DENIED" in denied("GRANT SELECT ON system.* TO reader", schema)


def test_rejected_tokens(started_cluster):
    for bad in [
        person("acme/alice", "acme", aud="console"),
        person("acme/alice", "acme", exp_in="-3600"),
        person("acme/alice", "acme", kid="cert-unknown"),
        person("acme/alice", "acme", iss="http://evil.test"),
        person("acme/alice", "acme")[:-4] + "AAAA",
        "not-a-token",
    ]:
        code, body = http("SELECT 1", bad)
        assert code == "516" or "AUTHENTICATION_FAILED" in body, body


def test_bearer_does_not_mix_with_a_password(started_cluster):
    code, body = http("SELECT currentUser()", person("acme/alice", "acme"), "?user=default")
    assert code != "200" and "not allowed to use" in body, body


def test_native_protocol_jwt(started_cluster):
    bob = person("zoo/bob", "zoo")
    assert native("SELECT currentUser(), currentOrg() FORMAT TSV", bob) == "zoo/bob\tzoo\n"
    assert native("SELECT count() FROM event.fact", bob) == "1\n"
