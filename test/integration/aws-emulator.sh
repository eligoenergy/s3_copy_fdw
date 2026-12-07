#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(cd "$(dirname "$0")/../.." && pwd)
integration_dir="$repo_dir/test/integration"
source "$integration_dir/common.sh"

test_dir=$(mktemp -d /tmp/s3-copy-fdw-emulator-XXXXXX)
pg_bindir=$(pg_config --bindir)
postgres_port=${S3_COPY_TEST_POSTGRES_PORT:-55432}
emulator_log="$test_dir/aws-emulator.jsonl"
emulator_stderr="$test_dir/aws-emulator.stderr"

for command in aws-emulator aws jq; do
  if ! command -v "$command" >/dev/null; then
    echo "required command not found: $command" >&2
    exit 1
  fi
done

cleanup() {
  local status=$?
  if [[ $status -ne 0 ]]; then
    [[ -f "$test_dir/postgres.log" ]] && sed -n '1,200p' "$test_dir/postgres.log" >&2
    [[ -f "$emulator_log" ]] && tail -100 "$emulator_log" >&2
    [[ -f "$emulator_stderr" ]] && tail -100 "$emulator_stderr" >&2
  fi
  stop_postgres "$pg_bindir" "$test_dir"
  stop_process "${emulator_pid:-}"
  rm -rf "$test_dir"
  return "$status"
}
trap cleanup EXIT

aws-emulator --port 0 --telemetry off --idle-timeout 120 \
  >"$emulator_log" 2>"$emulator_stderr" &
emulator_pid=$!

startup=''
for _ in $(seq 1 100); do
  startup=$(jq -c \
    'select(.fields.message == "emulator server information") | .fields' \
    "$emulator_log" 2>/dev/null | tail -1 || true)
  [[ -n "$startup" ]] && break
  if ! kill -0 "$emulator_pid" 2>/dev/null; then
    echo "AWS Emulator exited before becoming ready" >&2
    exit 1
  fi
  sleep 0.1
done

if [[ -z "$startup" ]]; then
  echo "timed out waiting for AWS Emulator" >&2
  exit 1
fi

endpoint=$(jq -r '.endpoint_url' <<<"$startup")
config_file=$(jq -r '.config_file' <<<"$startup")
ca_file=$(jq -r '.ca_file' <<<"$startup")
credentials_file=$(dirname "$config_file")/emulator_credentials

for _ in $(seq 1 100); do
  [[ -s "$credentials_file" && -s "$ca_file" ]] && break
  sleep 0.1
done

if [[ ! -s "$credentials_file" || ! -s "$ca_file" ]]; then
  echo "AWS Emulator did not create credentials and CA files" >&2
  exit 1
fi

aws_env=(
  env
  AWS_ENDPOINT_URL="$endpoint"
  AWS_SHARED_CREDENTIALS_FILE="$credentials_file"
  AWS_CONFIG_FILE="$config_file"
  AWS_CA_BUNDLE="$ca_file"
  AWS_EC2_METADATA_DISABLED=true
  AWS_DISABLE_HOST_PREFIX_INJECTION=true
  AWS_REGION=us-east-1
  AWS_DEFAULT_REGION=us-east-1
)

bucket=s3-copy-fdw-test
object_key='fixtures/path with spaces/100% sample.csv'
malformed_key='fixtures/path with spaces/100% malformed.csv'

"${aws_env[@]}" aws s3api create-bucket --bucket "$bucket" >/dev/null
"${aws_env[@]}" aws s3api put-object \
  --bucket "$bucket" \
  --key "$object_key" \
  --body "$repo_dir/test/fixtures/test-bucket/sample.csv" >/dev/null
"${aws_env[@]}" aws s3api put-object \
  --bucket "$bucket" \
  --key "$malformed_key" \
  --body "$repo_dir/test/fixtures/test-bucket/malformed.csv" >/dev/null

access_key=$("${aws_env[@]}" aws configure get aws_access_key_id)
secret_key=$("${aws_env[@]}" aws configure get aws_secret_access_key)

declare -A test_config=(
  [repo_dir]="$repo_dir"
  [integration_dir]="$integration_dir"
  [test_dir]="$test_dir"
  [pg_bindir]="$pg_bindir"
  [postgres_port]="$postgres_port"
  [endpoint]="$endpoint"
  [ca_file]="$ca_file"
  [use_ca]=true
  [use_compatibility_options]=false
  [access_key]="$access_key"
  [secret_key]="$secret_key"
  [bucket]="$bucket"
  [object_key]="$object_key"
  [malformed_key]="$malformed_key"
)

run_fdw_checks test_config

echo "AWS Emulator integration test passed"
