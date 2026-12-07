\set ON_ERROR_STOP on
\getenv access_key S3_COPY_TEST_ACCESS_KEY
\getenv secret_key S3_COPY_TEST_SECRET_KEY

CREATE FUNCTION s3_copy_fdw_handler()
RETURNS fdw_handler
AS :'module_path'
LANGUAGE C STRICT;

CREATE FUNCTION s3_copy_fdw_validator(text[], oid)
RETURNS void
AS :'module_path'
LANGUAGE C STRICT;

CREATE FOREIGN DATA WRAPPER s3_copy_fdw
HANDLER s3_copy_fdw_handler
VALIDATOR s3_copy_fdw_validator;

\if :use_ca
CREATE SERVER test_s3
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (
  region 'us-east-1',
  endpoint :'endpoint',
  ca_file :'ca_file'
);
\else
CREATE SERVER test_s3
FOREIGN DATA WRAPPER s3_copy_fdw
OPTIONS (
  region 'us-east-1',
  endpoint :'endpoint'
);
\endif

\if :use_compatibility_options
CREATE USER MAPPING FOR PUBLIC
SERVER test_s3
OPTIONS (aws_access_key :'access_key');
ALTER USER MAPPING FOR PUBLIC SERVER test_s3
OPTIONS (ADD aws_secret_key :'secret_key');
\else
CREATE USER MAPPING FOR PUBLIC
SERVER test_s3
OPTIONS (
  access_key :'access_key',
  secret_key :'secret_key'
);
\endif

CREATE ROLE s3_copy_reader
  LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE NOREPLICATION;
CREATE SCHEMA s3_copy_test AUTHORIZATION s3_copy_reader;
GRANT USAGE ON FOREIGN SERVER test_s3 TO s3_copy_reader;
SET ROLE s3_copy_reader;

CREATE FOREIGN TABLE s3_copy_test.sample_csv (
  id integer,
  observed_at timestamptz,
  amount numeric,
  note text
)
SERVER test_s3
\if :use_compatibility_options
OPTIONS (
  hostname 'ignored.example.invalid',
  bucketname :'bucket',
  filename :'object_key',
  format 'csv',
  header 'true',
  encoding 'UTF8'
);
\else
OPTIONS (
  bucket :'bucket',
  key :'object_key',
  header 'true',
  encoding 'UTF8'
);
\endif

CREATE FOREIGN TABLE s3_copy_test.malformed_csv (
  id integer,
  observed_at timestamptz,
  amount numeric,
  note text
)
SERVER test_s3
OPTIONS (
  bucket :'bucket',
  key :'malformed_key',
  header 'true',
  encoding 'UTF8'
);
