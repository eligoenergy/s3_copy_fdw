#!/usr/bin/env bash
set -euo pipefail

repo_dir=$(cd "$(dirname "$0")/../.." && pwd)
versions=${S3_COPY_TEST_PG_VERSIONS:-"15 16 17 18"}

for version in $versions; do
  case "$version" in
    15|16|17|18) ;;
    *)
      echo "unsupported PostgreSQL test version: $version" >&2
      exit 1
      ;;
  esac

  echo "Testing PostgreSQL $version"
  docker run --rm \
    -e PG_MAJOR="$version" \
    -v "$repo_dir:/src:ro" \
    --tmpfs /build:exec,size=2g \
    --tmpfs /tmp:exec,size=1g \
    -w /build \
    "postgres:$version-bookworm" \
    bash -ec '
      apt-get update >/dev/null
      apt-get install -y --no-install-recommends \
        build-essential libcurl4-openssl-dev pkg-config \
        postgresql-server-dev-$PG_MAJOR python3 >/dev/null
      cp -a /src/. /build/
      make clean all >/dev/null
      chown -R postgres:postgres /build
      gosu postgres make integration
    '
done
