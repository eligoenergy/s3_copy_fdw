EXTENSION = s3_copy_fdw
EXTVERSION = 0.0.1
MODULE_big = s3_copy_fdw
PGFILEDESC = "s3_copy_fdw - read CSV objects from S3"
OBJS = src/s3_copy_fdw.o
DATA = $(EXTENSION)--$(EXTVERSION).sql
DOCS = README.md
REGRESS = s3_copy_fdw

PG_CONFIG ?= pg_config
PKG_CONFIG ?= pkg-config
PGXS := $(shell $(PG_CONFIG) --pgxs)

PG_CPPFLAGS += -DS3_COPY_FDW_VERSION='"$(EXTVERSION)"'
PG_CPPFLAGS += $(shell $(PKG_CONFIG) --cflags libcurl)
SHLIB_LINK += $(shell $(PKG_CONFIG) --libs libcurl)

include $(PGXS)

.PHONY: check-deps
check-deps:
	@$(PKG_CONFIG) --atleast-version=7.75 libcurl || { \
		echo "s3_copy_fdw requires libcurl 7.75 or newer" >&2; \
		exit 1; \
	}

$(OBJS): | check-deps

.PHONY: integration
integration: all
	bash test/integration/http.sh

.PHONY: integration-aws-emulator
integration-aws-emulator: all
	bash test/integration/aws-emulator.sh

.PHONY: integration-matrix
integration-matrix:
	bash test/integration/postgres-matrix.sh
