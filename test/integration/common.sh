start_postgres() {
  local pg_bindir=$1
  local test_dir=$2
  local port=$3

  "$pg_bindir/initdb" -D "$test_dir/pgdata" -A trust --no-locale >/dev/null
  "$pg_bindir/pg_ctl" -D "$test_dir/pgdata" \
    -o "-k $test_dir -p $port -c listen_addresses=''" \
    -l "$test_dir/postgres.log" start >/dev/null
}

stop_postgres() {
  local pg_bindir=$1
  local test_dir=$2

  if [[ -f "$test_dir/pgdata/postmaster.pid" ]]; then
    "$pg_bindir/pg_ctl" -D "$test_dir/pgdata" -m immediate stop \
      >/dev/null 2>&1 || true
  fi
}

stop_process() {
  local pid=${1:-}

  if [[ -n "$pid" ]]; then
    kill "$pid" >/dev/null 2>&1 || true
    wait "$pid" 2>/dev/null || true
  fi
}

assert_sample_rows() {
  local command_name=$1
  local -n psql_command=$command_name
  local actual
  local expected

  actual=$("${psql_command[@]}" -At -F '|' <<'SQL'
SELECT id,
       observed_at AT TIME ZONE 'UTC',
       coalesce(amount::text, '<null>'),
       replace(note, E'\n', '<NL>')
FROM s3_copy_test.sample_csv
ORDER BY id;
SQL
)
  expected=$'1|2026-12-04 14:30:00|12.50|hello, world\n2|2026-12-04 15:00:00|<null>|two<NL>lines\n3|2026-12-04 15:30:00|7.25|plain'

  if [[ "$actual" != "$expected" ]]; then
    echo "unexpected query output" >&2
    diff -u <(printf '%s\n' "$expected") <(printf '%s\n' "$actual") >&2 || true
    return 1
  fi
}

assert_constrained_reader() {
  local command_name=$1
  local -n psql_command=$command_name
  local privileges

  privileges=$("${psql_command[@]}" -At -F '|' -c \
    "SELECT current_user, pg_has_role(current_user, 'pg_execute_server_program', 'MEMBER')")
  if [[ "$privileges" != "s3_copy_reader|f" ]]; then
    echo "query did not run as the constrained role: $privileges" >&2
    return 1
  fi
}

run_fdw_checks() {
  local config_name=$1
  local -n config=$config_name
  local admin_psql
  local reader_psql
  local recovered
  local count
  local limit

  start_postgres \
    "${config[pg_bindir]}" "${config[test_dir]}" "${config[postgres_port]}"

  admin_psql=(
    psql -X -v ON_ERROR_STOP=1
    -h "${config[test_dir]}" -p "${config[postgres_port]}" -d postgres
  )
  S3_COPY_TEST_ACCESS_KEY="${config[access_key]}" \
  S3_COPY_TEST_SECRET_KEY="${config[secret_key]}" \
  "${admin_psql[@]}" \
    -v module_path="${config[repo_dir]}/s3_copy_fdw" \
    -v endpoint="${config[endpoint]}" \
    -v ca_file="${config[ca_file]}" \
    -v use_ca="${config[use_ca]}" \
    -v use_compatibility_options="${config[use_compatibility_options]}" \
    -v bucket="${config[bucket]}" \
    -v object_key="${config[object_key]}" \
    -v malformed_key="${config[malformed_key]}" \
    -f "${config[integration_dir]}/setup.sql" >/dev/null

  reader_psql=(
    psql -X -v ON_ERROR_STOP=1
    -h "${config[test_dir]}" -p "${config[postgres_port]}"
    -d postgres -U s3_copy_reader
  )

  assert_sample_rows reader_psql
  assert_constrained_reader reader_psql

  recovered=$("${reader_psql[@]}" -qAt <<'SQL'
DO $$
BEGIN
  BEGIN
    PERFORM count(*) FROM s3_copy_test.malformed_csv;
    RAISE EXCEPTION 'malformed CSV unexpectedly succeeded';
  EXCEPTION
    WHEN bad_copy_file_format THEN NULL;
  END;

  IF EXISTS (
    SELECT 1
    FROM pg_stat_progress_copy
    WHERE pid = pg_backend_pid()
  ) THEN
    RAISE EXCEPTION 'COPY progress remained active after scan error';
  END IF;

  BEGIN
    PERFORM 1 / (id - id)
    FROM s3_copy_test.sample_csv
    LIMIT 1;
    RAISE EXCEPTION 'upper-plan error unexpectedly succeeded';
  EXCEPTION
    WHEN division_by_zero THEN NULL;
  END;

  IF EXISTS (
    SELECT 1
    FROM pg_stat_progress_copy
    WHERE pid = pg_backend_pid()
  ) THEN
    RAISE EXCEPTION 'COPY progress remained active after upper-plan error';
  END IF;
END
$$;

SELECT count(*) FROM s3_copy_test.sample_csv;
SQL
)
  if [[ "$recovered" != "3" ]]; then
    echo "scan did not recover from a COPY error: $recovered" >&2
    return 1
  fi

  "${reader_psql[@]}" -c \
    "CREATE TABLE s3_copy_test.loaded AS SELECT * FROM s3_copy_test.sample_csv" \
    >/dev/null
  count=$("${reader_psql[@]}" -At -c \
    "SELECT count(*) FROM s3_copy_test.loaded")
  if [[ "$count" != "3" ]]; then
    echo "rescan query returned $count rows, expected 3" >&2
    return 1
  fi

  limit=$("${reader_psql[@]}" -At -c \
    "SELECT id FROM s3_copy_test.sample_csv LIMIT 1")
  if [[ "$limit" != "1" ]]; then
    echo "LIMIT query returned '$limit', expected 1" >&2
    return 1
  fi
}
