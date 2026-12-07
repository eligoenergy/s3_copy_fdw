\echo Use "CREATE EXTENSION s3_copy_fdw" to load this file. \quit

CREATE FUNCTION s3_copy_fdw_handler()
RETURNS fdw_handler
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT;

CREATE FUNCTION s3_copy_fdw_validator(text[], oid)
RETURNS void
AS 'MODULE_PATHNAME'
LANGUAGE C STRICT;

CREATE FOREIGN DATA WRAPPER s3_copy_fdw
HANDLER s3_copy_fdw_handler
VALIDATOR s3_copy_fdw_validator;

COMMENT ON FOREIGN DATA WRAPPER s3_copy_fdw IS
  'Read-only, streaming CSV access to S3 objects';
