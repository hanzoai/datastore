---
description: 'Authenticate every caller with a Hanzo IAM access token and confine each organization to its own rows'
slug: /operations/external-authenticators/iam
title: 'Hanzo IAM'
---

# Hanzo IAM {#iam}

The IAM user directory authenticates callers with a [Hanzo IAM](https://hanzo.id) access token. There are
no stored users and no database passwords: a caller presents a token, Datastore verifies it against the
issuer's published keys, and the session's identity, roles and organization come from the token.

## The contract {#contract}

**Credential.** A Hanzo IAM access token, a JWT issued by the configured issuer (default
`https://hanzo.id`) for the configured audience (default `datastore`). A client obtains one with the
`resource=datastore` parameter (RFC 8707) on its token request, e.g. the `client_credentials` grant.

- Native protocol: the client's JWT login (`datastore client --jwt <token>`; drivers send the user
  ` JWT AUTHENTICATION ` with the token as the password).
- HTTP: `Authorization: Bearer <token>`. A bearer token next to `user`/`password` query parameters or
  `X-Datastore-User`/`X-Datastore-Key` headers is refused, never silently ignored.

**Validation.** Every token is checked for:

- signature, with a key from the issuer's JWKS. The keys come from OIDC discovery
  (`<issuer>/.well-known/openid-configuration` → `jwks_uri`); the discovery document must name the same
  issuer, and `jwks_uri` must be `https` (plain `http` only when the issuer itself is `http`). The keys are
  cached for an hour; a token naming an unknown `kid` triggers a refetch, at most once every 30 seconds.
  If the issuer is unreachable, the keys already held stay in service.
- algorithm: `RS256`, `ES256` (P-256) or `EdDSA` (Ed25519). The key named by `kid` decides the one
  algorithm it verifies and the header must agree. `none`, `HS*` and everything else is refused.
  RSA keys under 2048 bits, keys marked for another `use`, and a `kid` published twice are ignored.
- `iss` equal to the issuer; `aud` containing the audience; `exp` present and not past; `nbf` and `iat`
  not in the future. Each time check allows 60 seconds of clock skew.
- `sub` present, printable, at most 256 bytes; `tokenType`, when present, is `access-token`; a header
  with `crit` is refused.

A native connection ends with its token: every query checks the token's `exp`.

**Identity.** The user is ephemeral, held in memory and named by `sub` (`<org>/<name>` for a person,
`<appOwner>/<app>` for a program). It has no roles of its own. A token whose `sub` names a user of
another directory (e.g. `users.xml`) is refused.

The claims are read exactly as [hanzoai/authz](https://github.com/hanzoai/authz) publishes them, and the
two readers are held to one statement of them: authz's `testdata/claims.json`, which authz's own tests
and this server's gtests both run (it is embedded from the `contrib/authz` submodule).

- **Organization** is the bearer's HOME org: the first entry of the signed `orgs` membership set, which
  IAM writes home-first from the user record (`authz.Claims.Home`). A token with no membership set, an
  empty one, or one whose first entry names no org has no organization. A malformed `orgs` (not an
  array of objects with string `org`/`role`) is refused.
- **`owner` decides nothing.** IAM stamps the org of the APPLICATION a token was minted through into
  it, so reading it would let a person choose their tenant, and reach SuperAdmin, by choosing an
  application.
- **Program**: IAM signed `type: application` (a `client_credentials` or workload token). Its
  organization is a membership IAM granted its application, if any; never its `owner`.
- **Person**: not a program, and a member of at least one org (`!authz.Claims.Machine`).
- **SuperAdmin**: a person whose home org is exactly `admin`, in a token signed with the admin org's own
  key (`superadmin_kid`, default `cert-admin`). Never a program, never by an `admin` membership next to
  another home org, never by `owner`.

The organization is bound to the session and read in SQL as
[`currentOrg()`](/sql-reference/functions/other-functions#currentOrg): `Nullable(String)`, `NULL` without
one and for every login that is not an IAM token. So a row policy

```sql
CREATE ROW POLICY tenant ON event.* USING org = currentOrg() TO tenant;
```

shows each caller its own organization's rows, and a caller without an organization no row at all
(`org = NULL` matches nothing, including rows whose `org` is `''`).

**Roles.** Granted per session, from the token, by the rules below. Roles and row policies are ordinary
SQL objects; the directory only decides which roles a token holds. A role a rule names that does not
exist is not granted (and is logged). Two tokens of one subject never share authorization: roles and
organization belong to the session, not the user, a named HTTP session (`session_id`) opened by one
token refuses a token carrying other roles or another organization, query cache entries are readable
only in the organization that wrote them, and asynchronous inserts are batched and flushed per session
authorization.

## Configuration {#configuration}

One section in `config.d`. Nothing in it is secret.

```xml
<clickhouse>
    <user_directories>
        <iam>
            <issuer>https://hanzo.id</issuer>
            <audience>datastore</audience>
            <superadmin_kid>cert-admin</superadmin_kid>

            <!-- Granted to every identity. -->
            <roles>
                <tenant/>
            </roles>

            <rules>
                <!-- A program: a client_credentials token (type = "application") issued to this application (azp). -->
                <rule>
                    <application>hanzo-cloud</application>
                    <role>sink</role>
                </rule>
                <!-- A person: not a program, and a member of at least one org. -->
                <rule>
                    <person/>
                    <role>reader</role>
                </rule>
                <!-- SuperAdmin: a person whose home org is admin, signed with superadmin_kid. -->
                <rule>
                    <superadmin/>
                    <role>superadmin</role>
                </rule>
            </rules>
        </iam>
    </user_directories>
</clickhouse>
```

| Element | Meaning |
|---|---|
| `issuer` | OIDC issuer, an absolute `https` URL. Default `https://hanzo.id`. |
| `audience` | Required member of `aud`. Default `datastore`. |
| `superadmin_kid` | The admin org's signing key; SuperAdmin holds only for a token it signed. Default `cert-admin`. |
| `roles` | Roles every identity holds. |
| `rules/rule` | One matcher and one `role`. Matchers: `<application>client-id</application>` (a program token whose `azp` is that client id), `<person/>` (a person, as above), `<superadmin/>` (SuperAdmin, as above). Rules add up; a rule with no matcher, two matchers or no role is a configuration error. |

The Hanzo image ships this section as `/etc/datastore-server/config.d/datastore-iam.xml`
(`docker/server/datastore-iam.xml`). A binary without the IAM directory refuses to start on it, so it
ships only with one that has it.

## Roles and row policies for Hanzo {#hanzo}

Two roles ship with the image as users-config roles (`docker/server/datastore-iam-roles.xml`, installed
in `users.d`), because something has to exist before the first migration can run:

- `superadmin`: `GRANT ALL ON *.* WITH GRANT OPTION`.
- `schema`: what a schema's owning service needs to run its own migrations as its own IAM application,
  with no person, no SuperAdmin and no password. DDL and row policies on `event.*` and `attic.*`, `SELECT`
  and `INSERT` on `event.*` with grant option (so it can give the event-plane roles their rights and
  nothing outside `event`), `CREATE ROLE` on exactly `tenant`, `reader`, `writer` and `sink`, and reads of
  the `system` tables its guards query.

The event plane's own roles and policies are `hanzoai/o11y` `deploy/datastore/migrations/0005_iam_roles.sql`,
run by the o11y application under `schema`:

```sql
CREATE ROLE IF NOT EXISTS tenant;
CREATE ROLE IF NOT EXISTS reader;
CREATE ROLE IF NOT EXISTS writer;
CREATE ROLE IF NOT EXISTS sink;

GRANT SELECT ON event.* TO reader;
GRANT INSERT ON event.* TO writer;
GRANT INSERT ON event.fact TO sink;

CREATE ROW POLICY OR REPLACE tenant ON event.* USING org = currentOrg() AS PERMISSIVE TO tenant;
CREATE ROW POLICY OR REPLACE superadmin ON event.* USING 1 AS PERMISSIVE TO superadmin;
CREATE ROW POLICY OR REPLACE schema ON event.* USING 1 AS PERMISSIVE TO schema;
```

The confinement is on `tenant`, the role every identity holds, so a role granted `SELECT` later is
confined without anyone extending the policy. `schema` sees every row of its own plane, because a
migration that backfills would otherwise read none and copy nothing. Row policies filter reads only;
`sink` and `writer` are the platform's ingest and insert rows for every organization.

## Limits {#limits}

- A distributed query reaches other replicas as the initiating user; IAM users exist only on the replica
  that verified the token, so such queries fail rather than run unconfined.
- A view created by an IAM user with `SQL SECURITY DEFINER` gets a definer with no roles; create views
  with `SQL SECURITY INVOKER` or name a stored definer.
- The ephemeral users stay in memory until restart (one small entry per distinct `sub`).
