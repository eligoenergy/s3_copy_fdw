#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(cd "$(dirname "$0")/../.." && pwd)
integration_dir="$repo_dir/test/integration"
source "$integration_dir/common.sh"

test_dir=$(mktemp -d /tmp/s3-copy-fdw-http-XXXXXX)
http_port=${S3_COPY_TEST_HTTP_PORT:-18080}
postgres_port=${S3_COPY_TEST_POSTGRES_PORT:-55432}
pg_bindir=$(pg_config --bindir)

cleanup() {
  local status=$?
  if [[ $status -ne 0 ]]; then
    [[ -f "$test_dir/postgres.log" ]] && sed -n '1,200p' "$test_dir/postgres.log" >&2
    [[ -f "$test_dir/http.log" ]] && sed -n '1,200p' "$test_dir/http.log" >&2
  fi
  stop_postgres "$pg_bindir" "$test_dir"
  stop_process "${http_pid:-}"
  rm -rf "$test_dir"
  return "$status"
}
trap cleanup EXIT

python3 -m http.server "$http_port" \
  --bind 127.0.0.1 \
  --directory "$repo_dir/test/fixtures" \
  >"$test_dir/http.log" 2>&1 &
http_pid=$!

declare -A test_config=(
  [repo_dir]="$repo_dir"
  [integration_dir]="$integration_dir"
  [test_dir]="$test_dir"
  [pg_bindir]="$pg_bindir"
  [postgres_port]="$postgres_port"
  [endpoint]="http://127.0.0.1:$http_port"
  [ca_file]=""
  [use_ca]=false
  [use_compatibility_options]=true
  [access_key]=test-access-key
  [secret_key]=test-secret-key
  [bucket]=test-bucket
  [object_key]=sample.csv
  [malformed_key]=malformed.csv
)

run_fdw_checks test_config

echo "HTTP integration test passed"
