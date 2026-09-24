-- currentOrg() is the organization of the session's IAM token, and NULL for any other login.
-- A row policy `USING org = currentOrg()` therefore shows such a session no row at all,
-- including rows whose org is empty.

SELECT currentOrg() IS NULL, toTypeName(currentOrg());

DROP TABLE IF EXISTS t_04614;
CREATE TABLE t_04614 (org LowCardinality(String), v UInt8) ENGINE = MergeTree ORDER BY org;
INSERT INTO t_04614 VALUES ('acme', 1), ('zoo', 2), ('', 3);

SELECT count() FROM t_04614 WHERE org = currentOrg();
SELECT count() FROM t_04614 WHERE org = currentOrg() OR org = 'zoo';

DROP TABLE t_04614;
