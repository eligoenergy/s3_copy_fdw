CREATE EXTENSION s3_copy_fdw;

SELECT extname, extversion
FROM pg_extension
WHERE extname = 's3_copy_fdw';

SELECT fdwhandler <> 0 AS has_handler,
       fdwvalidator <> 0 AS has_validator
FROM pg_foreign_data_wrapper
WHERE fdwname = 's3_copy_fdw';

CREATE SCHEMA extension_target;
ALTER EXTENSION s3_copy_fdw SET SCHEMA extension_target;

SELECT extnamespace::regnamespace AS extension_schema
FROM pg_extension
WHERE extname = 's3_copy_fdw';

ALTER EXTENSION s3_copy_fdw SET SCHEMA public;
DROP SCHEMA extension_target;

CREATE SERVER test_s3
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (
  region 'us-east-1',
  connect_timeout_ms '2500'
);

CREATE USER MAPPING FOR PUBLIC
SERVER test_s3
OPTIONS (aws_access_key 'test-access-key');

ALTER USER MAPPING FOR PUBLIC SERVER test_s3
OPTIONS (ADD aws_secret_key 'test-secret-key');

CREATE ROLE s3_copy_reader
  NOSUPERUSER NOCREATEDB NOCREATEROLE NOREPLICATION;
CREATE SCHEMA s3_copy_test AUTHORIZATION s3_copy_reader;
GRANT USAGE ON FOREIGN SERVER test_s3 TO s3_copy_reader;

SET ROLE s3_copy_reader;

SELECT current_user,
       pg_has_role(current_user, 'pg_execute_server_program', 'MEMBER')
         AS can_execute_program;

CREATE FOREIGN TABLE s3_copy_test.sample_csv (
  id integer,
  observed_at timestamptz,
  amount numeric,
  note text
)
SERVER test_s3
OPTIONS (
  hostname 's3.example.invalid',
  bucketname 'test-bucket',
  filename 'path with spaces/sample.csv',
  format 'csv',
  delimiter ',',
  quote '"',
  escape '"',
  header 'true',
  null '',
  encoding 'UTF8',
  empty_as_null 'true'
);

SELECT option_name, option_value
FROM pg_options_to_table(
  (SELECT ftoptions
   FROM pg_foreign_table
   WHERE ftrelid = 's3_copy_test.sample_csv'::regclass)
)
ORDER BY option_name;

\set VERBOSITY terse

CREATE FOREIGN TABLE s3_copy_test.invalid_format (id integer)
SERVER test_s3
OPTIONS (bucket 'test-bucket', key 'sample.csv', format 'json');

CREATE FOREIGN TABLE s3_copy_test.missing_bucket (id integer)
SERVER test_s3
OPTIONS (key 'sample.csv');

CREATE FOREIGN TABLE s3_copy_test.invalid_bucket_path (id integer)
SERVER test_s3
OPTIONS (bucket 'test-bucket/prefix', key 'sample.csv');

CREATE FOREIGN TABLE s3_copy_test.invalid_bucket_dot (id integer)
SERVER test_s3
OPTIONS (bucket '..', key 'sample.csv');

CREATE FOREIGN TABLE s3_copy_test.invalid_delimiter (id integer)
SERVER test_s3
OPTIONS (bucket 'test-bucket', key 'sample.csv', delimiter '::');

CREATE FOREIGN TABLE s3_copy_test.conflicting_bucket (id integer)
SERVER test_s3
OPTIONS (
  bucket 'test-bucket',
  bucketname 'legacy-test-bucket',
  key 'sample.csv'
);

CREATE FOREIGN TABLE s3_copy_test.dot_segment_key (id integer)
SERVER test_s3
OPTIONS (bucket 'test-bucket', key 'source/../sample.csv');

RESET ROLE;

ALTER USER MAPPING FOR PUBLIC SERVER test_s3
OPTIONS (ADD session_token E'invalid\ntoken');

CREATE SERVER invalid_protocol
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (endpoint 'file:///tmp/sample.csv');

CREATE SERVER invalid_timeout
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (connect_timeout_ms '0');

CREATE SERVER conflicting_endpoint
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (endpoint 'https://example.invalid', hostname 'example.invalid');

DROP FOREIGN TABLE s3_copy_test.sample_csv;
DROP SCHEMA s3_copy_test;
DROP USER MAPPING FOR PUBLIC SERVER test_s3;
DROP SERVER test_s3;
DROP ROLE s3_copy_reader;
DROP EXTENSION s3_copy_fdw;
