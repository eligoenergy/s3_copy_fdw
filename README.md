# s3_copy_fdw

`s3_copy_fdw` is a small, read-only PostgreSQL foreign data wrapper for CSV
objects in Amazon S3. It uses libcurl for HTTPS and AWS Signature Version 4,
then feeds the response into PostgreSQL's own `COPY FROM` CSV parser. Its
narrow job is to stream an S3 object through PostgreSQL's COPY machinery.

This is an early proof of concept targeting PostgreSQL 15 through 18. It has
been kept deliberately narrow: one object per foreign table and explicit AWS
access-key credentials. There is no Python, AWS SDK, Arrow, or embedded query
engine.

## Dependencies

- PostgreSQL server development files, version 15 through 18
- libcurl 7.75 or newer, built with AWS SigV4 and asynchronous DNS support
- `pkg-config`

Build and install with PGXS:

```sh
make
sudo make install
```

## Example

```sql
CREATE EXTENSION s3_copy_fdw;

CREATE SERVER s3_data
  FOREIGN DATA WRAPPER s3_copy_fdw
  OPTIONS (region 'us-east-1');

CREATE USER MAPPING FOR CURRENT_USER
  SERVER s3_data
  OPTIONS (
    access_key 'AKIA...',
    secret_key '...'
  );

CREATE FOREIGN TABLE incoming_usage (
  account_id bigint,
  interval_start timestamptz,
  quantity numeric,
  note text
)
SERVER s3_data
OPTIONS (
  bucket 'example-data',
  key 'incoming/usage.csv',
  header 'true',
  encoding 'UTF8'
);

INSERT INTO usage
SELECT * FROM incoming_usage;
```

Server options:

- `region` (default `us-east-1`)
- `endpoint` (an HTTP or HTTPS URL for S3-compatible services and tests;
  HTTPS is strongly recommended outside local test environments)
- `hostname` (compatibility alias for an HTTPS endpoint host; cannot be used with
  `endpoint`)
- `ca_file` (a PEM CA bundle for a custom HTTPS endpoint)
- `connect_timeout_ms` (default `10000`)

User-mapping options:

- `access_key` (required)
- `secret_key` (required)
- `session_token` (optional)
- `aws_access_key` and `aws_secret_key` are accepted as compatibility aliases

Foreign-table options:

- `bucket` (required; `bucketname` is accepted as a compatibility alias)
- `key` (required; `filename` is accepted as a compatibility alias)
- `hostname` is accepted and ignored at table scope for compatibility with
  existing definitions
- `format 'csv'` is accepted for compatibility; other formats are rejected
- `empty_as_null` (default `true`) applies PostgreSQL `FORCE_NULL` to every
  column. With the default empty `null` marker, this maps quoted and unquoted
  empty fields to SQL NULL. With a custom `null` marker, it also maps quoted
  occurrences of that marker to SQL NULL. Set it to `false` for native
  PostgreSQL CSV behavior.
- PostgreSQL CSV options `header`, `delimiter`, `quote`, `escape`, `null`, and
  `encoding`

The endpoint uses path-style requests (`endpoint/bucket/key`) in this PoC.
Transfers are restricted to HTTP and HTTPS even when libcurl supports other
protocols. Redirects are not followed.
Credentials are only read from the applicable user mapping and are never
included in `EXPLAIN` output.

## Permissions

Installing the extension, creating the foreign server, and creating user
mappings are administrator operations. A workload role only needs `USAGE` on
the foreign server and the ordinary schema/table permissions needed for its
pipeline. It does not need membership in `pg_execute_server_program`, and the
FDW never launches a process or invokes a shell.

A `PUBLIC` user mapping is supported for deployments where one fixed,
least-privilege credential pair is shared by many database roles. As with any
PostgreSQL user mapping, restrict ownership of the foreign server and mapping
to trusted administrators.

A role that can create or alter foreign tables using a server can choose any
bucket and key allowed by that server's IAM credentials. Grant those DDL
privileges only to roles that are trusted with the credential scope.

## Current limitations

- Reads a single, uncompressed object.
- Object keys containing `.` or `..` as complete path segments are rejected
  because libcurl's built-in AWS SigV4 implementation normalizes them.
- Uses explicit access keys; IAM role providers are not implemented yet.
- Does not push filters into S3. `LIMIT` still stops the streaming request
  early because PostgreSQL ends the foreign scan.
- Does not yet implement `ANALYZE`; planning uses conservative fixed row and
  network-cost estimates and performs no network request.
- Uses PostgreSQL CSV semantics. Empty fields default to SQL NULL, while
  malformed row widths remain strict.

## Tests

After installing the extension, `make installcheck` runs the standard PGXS
regression suite against a running PostgreSQL server. It verifies extension
packaging, option validation, compatibility aliases, and use by a constrained
non-superuser that is not a member of `pg_execute_server_program`.

`make integration` starts temporary PostgreSQL and HTTP servers and sends the
fixture through the bounded streaming and COPY paths. It queries the foreign
table and materializes it as the same constrained role. This test requires
Python 3 for its local HTTP server but makes no external network requests.

`make integration-aws-emulator` runs the full signed HTTPS path against the
official AWS Emulator. It starts an authenticated emulator, creates an S3
bucket, uploads the CSV with the AWS CLI, and reads it through the FDW. The
test requires `aws-emulator`, AWS CLI, `jq`, and permission to bind local
sockets. It performs the query and load under the same constrained role as the
HTTP integration test.

`make integration-matrix` runs the HTTP integration test in PostgreSQL 15
through 18 containers. It requires Docker and network access to install build
dependencies in the temporary containers. The integration scripts require
Bash 4.3 or newer.

## License

`s3_copy_fdw` is released under the PostgreSQL License. See [LICENSE](LICENSE).
