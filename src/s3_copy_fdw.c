/*
 * SPDX-License-Identifier: PostgreSQL
 *
 * s3_copy_fdw.c
 *
 * A deliberately small, read-only S3 CSV foreign data wrapper.  libcurl
 * handles HTTPS and AWS Signature Version 4; PostgreSQL's COPY machinery
 * handles CSV parsing and conversion to PostgreSQL data types.
 */

#include "postgres.h"

#include <curl/curl.h>

#include "access/reloptions.h"
#include "catalog/pg_foreign_data_wrapper.h"
#include "catalog/pg_foreign_server.h"
#include "catalog/pg_foreign_table.h"
#include "catalog/pg_user_mapping.h"
#include "commands/copy.h"
#include "commands/defrem.h"
#include "commands/explain.h"
#if PG_VERSION_NUM >= 180000
#include "commands/explain_format.h"
#include "commands/explain_state.h"
#endif
#include "executor/executor.h"
#include "foreign/fdwapi.h"
#include "foreign/foreign.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/planmain.h"
#include "optimizer/restrictinfo.h"
#include "utils/builtins.h"
#include "utils/palloc.h"
#include "utils/rel.h"

#ifndef S3_COPY_FDW_VERSION
#define S3_COPY_FDW_VERSION "0.0.1"
#endif

#if PG_VERSION_NUM >= 180000
PG_MODULE_MAGIC_EXT(
	.name = "s3_copy_fdw",
	.version = S3_COPY_FDW_VERSION
);
#else
PG_MODULE_MAGIC;
#endif

/*
 * Fixed per-scan ring buffer.  libcurl replays a paused write, so resume only
 * when one maximum write chunk fits; object size does not affect this bound.
 */
#define S3_COPY_BUFFER_SIZE (256 * 1024)
#define S3_COPY_POLL_TIMEOUT_MS 100
#define S3_COPY_DEFAULT_CONNECT_TIMEOUT_MS 10000L
#define S3_COPY_DEFAULT_STARTUP_COST 1000.0
#define S3_COPY_DEFAULT_TUPLE_COST 0.1

typedef struct S3CopyOptions
{
	char *bucket;
	char *key;
	char *region;
	char *endpoint;
	char *ca_file;
	char *access_key;
	char *secret_key;
	char *session_token;
	long connect_timeout_ms;
	bool empty_as_null;
	List *copy_options;
} S3CopyOptions;

typedef struct S3CopyStream
{
	CURL *easy;
	CURLM *multi;
	struct curl_slist *headers;
	char error[CURL_ERROR_SIZE];
	unsigned char *buffer;
	size_t capacity;
	size_t head;
	size_t length;
	bool paused;
	bool done;
	CURLcode result;
} S3CopyStream;

typedef struct S3CopyExecutionState
{
	S3CopyOptions options;
	S3CopyStream stream;
	CopyFromState cstate;
	EState *estate;
	ExprContext *econtext;
	MemoryContextCallback cleanup_callback;
} S3CopyExecutionState;

/*
 * PostgreSQL's COPY read callback has no opaque argument.  Backends are
 * single-threaded, so expose the current stream only around NextCopyFrom().
 */
static S3CopyStream *active_stream = NULL;

void _PG_init(void);

PG_FUNCTION_INFO_V1(s3_copy_fdw_handler);
PG_FUNCTION_INFO_V1(s3_copy_fdw_validator);

static void s3_copyGetForeignRelSize(PlannerInfo *root, RelOptInfo *baserel,
								  Oid foreigntableid);
static void s3_copyGetForeignPaths(PlannerInfo *root, RelOptInfo *baserel,
								Oid foreigntableid);
static ForeignScan *s3_copyGetForeignPlan(PlannerInfo *root,
										RelOptInfo *baserel,
										Oid foreigntableid,
										ForeignPath *best_path,
										List *tlist,
										List *scan_clauses,
										Plan *outer_plan);
static void s3_copyBeginForeignScan(ForeignScanState *node, int eflags);
static TupleTableSlot *s3_copyIterateForeignScan(ForeignScanState *node);
static void s3_copyReScanForeignScan(ForeignScanState *node);
static void s3_copyEndForeignScan(ForeignScanState *node);
static void s3_copyExplainForeignScan(ForeignScanState *node, ExplainState *es);

static bool s3_copy_is_copy_option(const char *name);
static void s3_copy_get_options(Oid foreigntableid, S3CopyOptions *options);
static void s3_copy_add_force_null_option(S3CopyOptions *options,
										Relation relation);
static void s3_copy_start_scan(S3CopyExecutionState *festate, Relation relation);
static void s3_copy_stream_open(S3CopyStream *stream,
							  const S3CopyOptions *options);
static void s3_copy_stream_close(S3CopyStream *stream);
static void s3_copy_stop_scan(S3CopyExecutionState *festate);
static void s3_copy_release_execution(S3CopyExecutionState *festate);
static void s3_copy_cleanup_callback(void *arg);
static int s3_copy_copy_read(void *outbuf, int minread, int maxread);

void
_PG_init(void)
{
	const curl_version_info_data *version_info;

	if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
		elog(ERROR, "s3_copy_fdw could not initialize libcurl");

	version_info = curl_version_info(CURLVERSION_NOW);
	if (version_info == NULL ||
		(version_info->features & CURL_VERSION_ASYNCHDNS) == 0)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("s3_copy_fdw requires libcurl with asynchronous DNS support")));
}

Datum
s3_copy_fdw_handler(PG_FUNCTION_ARGS)
{
	FdwRoutine *routine = makeNode(FdwRoutine);

	routine->GetForeignRelSize = s3_copyGetForeignRelSize;
	routine->GetForeignPaths = s3_copyGetForeignPaths;
	routine->GetForeignPlan = s3_copyGetForeignPlan;
	routine->BeginForeignScan = s3_copyBeginForeignScan;
	routine->IterateForeignScan = s3_copyIterateForeignScan;
	routine->ReScanForeignScan = s3_copyReScanForeignScan;
	routine->EndForeignScan = s3_copyEndForeignScan;
	routine->ExplainForeignScan = s3_copyExplainForeignScan;

	PG_RETURN_POINTER(routine);
}

static bool
s3_copy_valid_option(const char *name, Oid context)
{
	if (context == ForeignServerRelationId)
		return strcmp(name, "region") == 0 ||
			strcmp(name, "endpoint") == 0 ||
			strcmp(name, "hostname") == 0 ||
			strcmp(name, "ca_file") == 0 ||
			strcmp(name, "connect_timeout_ms") == 0;

	if (context == UserMappingRelationId)
		return strcmp(name, "access_key") == 0 ||
			strcmp(name, "secret_key") == 0 ||
			strcmp(name, "session_token") == 0 ||
			strcmp(name, "aws_access_key") == 0 ||
			strcmp(name, "aws_secret_key") == 0;

	if (context == ForeignTableRelationId)
		return strcmp(name, "hostname") == 0 ||
			strcmp(name, "bucket") == 0 ||
			strcmp(name, "bucketname") == 0 ||
			strcmp(name, "key") == 0 ||
			strcmp(name, "filename") == 0 ||
			strcmp(name, "format") == 0 ||
			strcmp(name, "empty_as_null") == 0 ||
			strcmp(name, "header") == 0 ||
			strcmp(name, "delimiter") == 0 ||
			strcmp(name, "quote") == 0 ||
			strcmp(name, "escape") == 0 ||
			strcmp(name, "null") == 0 ||
			strcmp(name, "encoding") == 0;

	return false;
}

static bool
s3_copy_is_http_endpoint(const char *value)
{
	if (pg_strncasecmp(value, "https://", 8) == 0)
		return value[8] != '\0';
	if (pg_strncasecmp(value, "http://", 7) == 0)
		return value[7] != '\0';
	return false;
}

static bool
s3_copy_is_region(const char *value)
{
	const unsigned char *position = (const unsigned char *) value;

	if (*position == '\0')
		return false;

	for (; *position != '\0'; position++)
	{
		if (!((*position >= 'a' && *position <= 'z') ||
			  (*position >= 'A' && *position <= 'Z') ||
			  (*position >= '0' && *position <= '9') ||
			  *position == '-'))
			return false;
	}

	return true;
}

static bool
s3_copy_has_dot_segment(const char *value)
{
	const char *segment = value;

	for (;;)
	{
		const char *end = strchr(segment, '/');
		size_t length = end != NULL ? (size_t) (end - segment) : strlen(segment);

		if ((length == 1 && segment[0] == '.') ||
			(length == 2 && segment[0] == '.' && segment[1] == '.'))
			return true;
		if (end == NULL)
			return false;
		segment = end + 1;
	}
}

static void
s3_copy_reject_header_controls(const char *name, const char *value)
{
	if (strpbrk(value, "\r\n") != NULL)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("option \"%s\" must not contain carriage returns or newlines",
						name)));
}

Datum
s3_copy_fdw_validator(PG_FUNCTION_ARGS)
{
	List *options_list = untransformRelOptions(PG_GETARG_DATUM(0));
	Oid context = PG_GETARG_OID(1);
	ListCell *lc;
	List *copy_options = NIL;
	bool has_bucket = false;
	bool has_key = false;
	bool has_access_key = false;
	bool has_secret_key = false;
	bool has_endpoint = false;
	bool has_hostname = false;

	if (context == ForeignTableRelationId)
		copy_options = list_make1(
			makeDefElem("format", (Node *) makeString("csv"), -1));

	foreach(lc, options_list)
	{
		DefElem *def = lfirst_node(DefElem, lc);
		const char *name = def->defname;
		const char *value = defGetString(def);

		if (!s3_copy_valid_option(name, context))
			ereport(ERROR,
					(errcode(ERRCODE_FDW_INVALID_OPTION_NAME),
					 errmsg("invalid option \"%s\"", name)));

		if (strcmp(name, "bucket") == 0 || strcmp(name, "bucketname") == 0)
		{
			if (has_bucket)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant bucket options")));
			if (value[0] == '\0')
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("bucket must not be empty")));
			if (strchr(value, '/') != NULL)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("bucket must be a single URL path component")));
			if (strcmp(value, ".") == 0 || strcmp(value, "..") == 0)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("bucket must not be \".\" or \"..\"")));
			has_bucket = true;
		}
		else if (strcmp(name, "key") == 0 || strcmp(name, "filename") == 0)
		{
			if (has_key)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant key options")));
			if (value[0] == '\0')
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("key must not be empty")));
			if (s3_copy_has_dot_segment(value))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("key must not contain \".\" or \"..\" path segments")));
			has_key = true;
		}
		else if (strcmp(name, "access_key") == 0 ||
				 strcmp(name, "aws_access_key") == 0)
		{
			if (has_access_key)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant access key options")));
			if (value[0] == '\0')
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("access key must not be empty")));
			s3_copy_reject_header_controls(name, value);
			has_access_key = true;
		}
		else if (strcmp(name, "secret_key") == 0 ||
				 strcmp(name, "aws_secret_key") == 0)
		{
			if (has_secret_key)
				ereport(ERROR,
						(errcode(ERRCODE_SYNTAX_ERROR),
						 errmsg("conflicting or redundant secret key options")));
			if (value[0] == '\0')
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("secret key must not be empty")));
			s3_copy_reject_header_controls(name, value);
			has_secret_key = true;
		}
		else if (strcmp(name, "session_token") == 0)
		{
			if (value[0] == '\0')
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("session token must not be empty")));
			s3_copy_reject_header_controls(name, value);
		}
		else if (strcmp(name, "region") == 0)
		{
			if (!s3_copy_is_region(value))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("region must contain only letters, digits, and hyphens")));
		}
		else if (strcmp(name, "endpoint") == 0)
		{
			s3_copy_reject_header_controls(name, value);
			if (!s3_copy_is_http_endpoint(value))
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("endpoint must be an HTTP or HTTPS URL")));
			has_endpoint = true;
		}
		else if (strcmp(name, "hostname") == 0)
		{
			if (context == ForeignServerRelationId)
			{
				if (value[0] == '\0' || strpbrk(value, "/?#@\r\n") != NULL)
					ereport(ERROR,
							(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							 errmsg("hostname must be a host name with an optional port")));
				has_hostname = true;
			}
		}
		else if (strcmp(name, "connect_timeout_ms") == 0)
		{
			long timeout;
			char *end = NULL;

			errno = 0;
			timeout = strtol(value, &end, 10);
			if (errno != 0 || end == value || *end != '\0' || timeout <= 0)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						 errmsg("connect_timeout_ms must be a positive integer")));
		}
		else if (context == ForeignTableRelationId &&
				 strcmp(name, "format") == 0 && pg_strcasecmp(value, "csv") != 0)
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("s3_copy_fdw only supports format \"csv\"")));
		else if (context == ForeignTableRelationId &&
				 strcmp(name, "empty_as_null") == 0)
			(void) defGetBoolean(def);
		else if (context == ForeignTableRelationId &&
				 s3_copy_is_copy_option(name))
			copy_options = lappend(copy_options, def);
	}

	if (context == ForeignTableRelationId)
		ProcessCopyOptions(NULL, NULL, true, copy_options);

	if (context == ForeignTableRelationId)
	{
		if (!has_bucket)
			ereport(ERROR,
					(errcode(ERRCODE_FDW_DYNAMIC_PARAMETER_VALUE_NEEDED),
					 errmsg("missing required option \"bucket\"")));
		if (!has_key)
			ereport(ERROR,
					(errcode(ERRCODE_FDW_DYNAMIC_PARAMETER_VALUE_NEEDED),
					 errmsg("missing required option \"key\"")));
	}

	if (context == ForeignServerRelationId && has_endpoint && has_hostname)
		ereport(ERROR,
				(errcode(ERRCODE_SYNTAX_ERROR),
				 errmsg("endpoint and hostname cannot be specified together")));

	PG_RETURN_VOID();
}

static void
s3_copyGetForeignRelSize(PlannerInfo *root, RelOptInfo *baserel,
						Oid foreigntableid)
{
	/* Avoid an S3 request during planning.  ANALYZE support can improve this. */
	baserel->rows = 1000;
}

static void
s3_copyGetForeignPaths(PlannerInfo *root, RelOptInfo *baserel,
					 Oid foreigntableid)
{
	Cost startup_cost = S3_COPY_DEFAULT_STARTUP_COST;
	Cost total_cost = startup_cost +
		baserel->rows * (cpu_tuple_cost + S3_COPY_DEFAULT_TUPLE_COST);
	ForeignPath *path;

#if PG_VERSION_NUM >= 180000
	path = create_foreignscan_path(root, baserel, NULL, baserel->rows, 0,
								   startup_cost, total_cost, NIL,
								   baserel->lateral_relids, NULL, NIL, NIL);
#elif PG_VERSION_NUM >= 170000
	path = create_foreignscan_path(root, baserel, NULL, baserel->rows,
								   startup_cost, total_cost, NIL,
								   baserel->lateral_relids, NULL, NIL, NIL);
#else
	path = create_foreignscan_path(root, baserel, NULL, baserel->rows,
								   startup_cost, total_cost, NIL,
								   baserel->lateral_relids, NULL, NIL);
#endif

	add_path(baserel, (Path *) path);
}

static ForeignScan *
s3_copyGetForeignPlan(PlannerInfo *root, RelOptInfo *baserel,
					Oid foreigntableid, ForeignPath *best_path,
					List *tlist, List *scan_clauses, Plan *outer_plan)
{
	scan_clauses = extract_actual_clauses(scan_clauses, false);

	return make_foreignscan(tlist,
							scan_clauses,
							baserel->relid,
							NIL,
							NIL,
							NIL,
							NIL,
							outer_plan);
}

static bool
s3_copy_is_copy_option(const char *name)
{
	return strcmp(name, "header") == 0 ||
		strcmp(name, "delimiter") == 0 ||
		strcmp(name, "quote") == 0 ||
		strcmp(name, "escape") == 0 ||
		strcmp(name, "null") == 0 ||
		strcmp(name, "encoding") == 0;
}

static void
s3_copy_apply_options(List *defs, S3CopyOptions *options, Oid context)
{
	ListCell *lc;

	foreach(lc, defs)
	{
		DefElem *def = lfirst_node(DefElem, lc);
		char *value = defGetString(def);

		if (context == ForeignServerRelationId)
		{
			if (strcmp(def->defname, "region") == 0)
				options->region = pstrdup(value);
			else if (strcmp(def->defname, "endpoint") == 0)
				options->endpoint = pstrdup(value);
			else if (strcmp(def->defname, "hostname") == 0)
				options->endpoint = psprintf("https://%s", value);
			else if (strcmp(def->defname, "ca_file") == 0)
				options->ca_file = pstrdup(value);
			else if (strcmp(def->defname, "connect_timeout_ms") == 0)
				options->connect_timeout_ms = strtol(value, NULL, 10);
		}
		else if (context == UserMappingRelationId)
		{
			if (strcmp(def->defname, "access_key") == 0 ||
				strcmp(def->defname, "aws_access_key") == 0)
				options->access_key = pstrdup(value);
			else if (strcmp(def->defname, "secret_key") == 0 ||
					 strcmp(def->defname, "aws_secret_key") == 0)
				options->secret_key = pstrdup(value);
			else if (strcmp(def->defname, "session_token") == 0)
				options->session_token = pstrdup(value);
		}
		else if (context == ForeignTableRelationId)
		{
			if (strcmp(def->defname, "bucket") == 0 ||
				strcmp(def->defname, "bucketname") == 0)
				options->bucket = pstrdup(value);
			else if (strcmp(def->defname, "key") == 0 ||
					 strcmp(def->defname, "filename") == 0)
				options->key = pstrdup(value);
			else if (strcmp(def->defname, "empty_as_null") == 0)
				options->empty_as_null = defGetBoolean(def);
			else if (s3_copy_is_copy_option(def->defname))
				options->copy_options = lappend(options->copy_options,
					makeDefElem(pstrdup(def->defname),
								(Node *) makeString(pstrdup(value)), -1));
		}
	}
}

static void
s3_copy_get_options(Oid foreigntableid, S3CopyOptions *options)
{
	ForeignTable *table;
	ForeignServer *server;
	UserMapping *mapping;

	memset(options, 0, sizeof(*options));
	options->region = pstrdup("us-east-1");
	options->connect_timeout_ms = S3_COPY_DEFAULT_CONNECT_TIMEOUT_MS;
	options->empty_as_null = true;
	options->copy_options = list_make1(
		makeDefElem("format", (Node *) makeString("csv"), -1));

	table = GetForeignTable(foreigntableid);
	server = GetForeignServer(table->serverid);
	mapping = GetUserMapping(GetUserId(), table->serverid);

	s3_copy_apply_options(server->options, options, ForeignServerRelationId);
	s3_copy_apply_options(mapping->options, options, UserMappingRelationId);
	s3_copy_apply_options(table->options, options, ForeignTableRelationId);

	if (options->access_key == NULL || options->secret_key == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_DYNAMIC_PARAMETER_VALUE_NEEDED),
				 errmsg("s3_copy_fdw requires access_key and secret_key in the user mapping")));

	s3_copy_reject_header_controls("access_key", options->access_key);
	s3_copy_reject_header_controls("secret_key", options->secret_key);
	if (options->session_token != NULL)
		s3_copy_reject_header_controls("session_token", options->session_token);
}

static void
s3_copy_add_force_null_option(S3CopyOptions *options, Relation relation)
{
	TupleDesc tuple_desc;
	List *column_names = NIL;
	int index;

	if (!options->empty_as_null)
		return;

	tuple_desc = RelationGetDescr(relation);
	for (index = 0; index < tuple_desc->natts; index++)
	{
		Form_pg_attribute attribute = TupleDescAttr(tuple_desc, index);

		if (!attribute->attisdropped)
			column_names = lappend(column_names,
								 makeString(pstrdup(NameStr(attribute->attname))));
	}

	options->copy_options = lappend(options->copy_options,
		makeDefElem("force_null", (Node *) column_names, -1));
}

static char *
s3_copy_encode_path(const char *value)
{
	/* Preserve S3 key separators while escaping reserved URL bytes for SigV4. */
	static const char hex[] = "0123456789ABCDEF";
	size_t length = strlen(value);
	char *encoded = palloc(length * 3 + 1);
	char *out = encoded;
	const unsigned char *in = (const unsigned char *) value;

	while (*in)
	{
		unsigned char ch = *in++;

		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
			(ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
			ch == '.' || ch == '~' || ch == '/')
			*out++ = (char) ch;
		else
		{
			*out++ = '%';
			*out++ = hex[ch >> 4];
			*out++ = hex[ch & 0x0f];
		}
	}
	*out = '\0';

	return encoded;
}

static size_t
s3_copy_stream_write(char *data, size_t size, size_t nmemb, void *userdata)
{
	S3CopyStream *stream = userdata;
	size_t amount = size * nmemb;
	size_t tail;
	size_t first;

	if (amount > stream->capacity - stream->length)
	{
		stream->paused = true;
		return CURL_WRITEFUNC_PAUSE;
	}

	tail = (stream->head + stream->length) % stream->capacity;
	first = Min(amount, stream->capacity - tail);
	memcpy(stream->buffer + tail, data, first);
	if (first < amount)
		memcpy(stream->buffer, data + first, amount - first);
	stream->length += amount;

	return amount;
}

static void
s3_copy_curl_check(CURLcode code, const char *operation)
{
	if (code != CURLE_OK)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("s3_copy_fdw %s failed: %s", operation,
						curl_easy_strerror(code))));
}

static void
s3_copy_multi_check(CURLMcode code, const char *operation)
{
	if (code != CURLM_OK)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("s3_copy_fdw %s failed: %s", operation,
						curl_multi_strerror(code))));
}

static void
s3_copy_stream_open(S3CopyStream *stream, const S3CopyOptions *options)
{
	char *endpoint;
	char *bucket;
	char *key;
	char *url;
	char *credentials;
	char *sigv4;
	CURLMcode mcode;

	memset(stream, 0, sizeof(*stream));
	stream->capacity = S3_COPY_BUFFER_SIZE;
	stream->buffer = malloc(stream->capacity);
	if (stream->buffer == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_OUT_OF_MEMORY),
				 errmsg("s3_copy_fdw could not allocate transfer buffer")));

	stream->easy = curl_easy_init();
	stream->multi = curl_multi_init();
	if (stream->easy == NULL || stream->multi == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_FDW_UNABLE_TO_CREATE_EXECUTION),
				 errmsg("s3_copy_fdw could not create a libcurl handle")));

	endpoint = options->endpoint != NULL
		? pstrdup(options->endpoint)
		: psprintf("https://s3.%s.amazonaws.com", options->region);
	while (strlen(endpoint) > 0 && endpoint[strlen(endpoint) - 1] == '/')
		endpoint[strlen(endpoint) - 1] = '\0';

	bucket = s3_copy_encode_path(options->bucket);
	key = s3_copy_encode_path(options->key);
	url = psprintf("%s/%s/%s", endpoint, bucket, key);
	credentials = psprintf("%s:%s", options->access_key, options->secret_key);
	sigv4 = psprintf("aws:amz:%s:s3", options->region);

	memset(stream->error, 0, sizeof(stream->error));
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_URL, url), "setting URL");
#if LIBCURL_VERSION_NUM >= 0x075500
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_PROTOCOLS_STR,
										 "http,https"), "restricting URL protocols");
#else
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_PROTOCOLS,
										 (long) (CURLPROTO_HTTP | CURLPROTO_HTTPS)),
					   "restricting URL protocols");
#endif
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_AWS_SIGV4, sigv4), "enabling AWS SigV4");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_USERPWD, credentials), "setting credentials");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_WRITEFUNCTION, s3_copy_stream_write), "setting write callback");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_WRITEDATA, stream), "setting write state");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_ERRORBUFFER, stream->error), "setting error buffer");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_CONNECTTIMEOUT_MS,
										 options->connect_timeout_ms), "setting connect timeout");
	/* PostgreSQL owns signal handling; the multi loop calls CHECK_FOR_INTERRUPTS. */
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_NOSIGNAL, 1L),
						   "disabling signals");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_FAILONERROR, 1L), "enabling HTTP errors");
	s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_USERAGENT,
										 "s3_copy_fdw/" S3_COPY_FDW_VERSION), "setting user agent");
	if (options->ca_file != NULL)
		s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_CAINFO,
										 options->ca_file), "setting CA file");

	if (options->session_token != NULL)
	{
		char *header = psprintf("x-amz-security-token: %s", options->session_token);
		stream->headers = curl_slist_append(stream->headers, header);
		if (stream->headers == NULL)
			ereport(ERROR,
					(errcode(ERRCODE_OUT_OF_MEMORY),
					 errmsg("s3_copy_fdw could not allocate HTTP headers")));
		s3_copy_curl_check(curl_easy_setopt(stream->easy, CURLOPT_HTTPHEADER,
										 stream->headers), "setting session token");
	}

	mcode = curl_multi_add_handle(stream->multi, stream->easy);
	s3_copy_multi_check(mcode, "starting transfer");
}

static void
s3_copy_stream_close(S3CopyStream *stream)
{
	if (active_stream == stream)
		active_stream = NULL;
	if (stream->multi != NULL && stream->easy != NULL)
		curl_multi_remove_handle(stream->multi, stream->easy);
	if (stream->easy != NULL)
		curl_easy_cleanup(stream->easy);
	if (stream->multi != NULL)
		curl_multi_cleanup(stream->multi);
	if (stream->headers != NULL)
		curl_slist_free_all(stream->headers);
	free(stream->buffer);
	memset(stream, 0, sizeof(*stream));
}

static void
s3_copy_stop_scan(S3CopyExecutionState *festate)
{
	if (festate->cstate != NULL)
	{
		CopyFromState cstate = festate->cstate;

		festate->cstate = NULL;
		EndCopyFrom(cstate);
	}
	s3_copy_stream_close(&festate->stream);
}

static void
s3_copy_release_execution(S3CopyExecutionState *festate)
{
	s3_copy_stop_scan(festate);
	if (festate->estate != NULL)
	{
		EState *estate = festate->estate;

		festate->estate = NULL;
		festate->econtext = NULL;
		FreeExecutorState(estate);
	}
}

static void
s3_copy_cleanup_callback(void *arg)
{
	S3CopyExecutionState *festate = arg;

	/*
	 * Child COPY and executor contexts have already been reset here.  Their
	 * normal and error paths release them earlier; only external resources are
	 * safe to release from this final backstop.
	 */
	s3_copy_stream_close(&festate->stream);
}

static void
s3_copy_stream_messages(S3CopyStream *stream)
{
	CURLMsg *message;
	int remaining;

	while ((message = curl_multi_info_read(stream->multi, &remaining)) != NULL)
	{
		if (message->msg == CURLMSG_DONE)
		{
			stream->done = true;
			stream->result = message->data.result;
		}
	}
}

static size_t
s3_copy_stream_consume(S3CopyStream *stream, unsigned char *destination,
					 size_t maximum)
{
	size_t amount = Min(maximum, stream->length);
	size_t first = Min(amount, stream->capacity - stream->head);

	memcpy(destination, stream->buffer + stream->head, first);
	if (first < amount)
		memcpy(destination + first, stream->buffer, amount - first);
	stream->head = (stream->head + amount) % stream->capacity;
	stream->length -= amount;

	return amount;
}

static void
s3_copy_transfer_error(S3CopyStream *stream)
{
	const char *detail = stream->error[0] != '\0'
		? stream->error
		: curl_easy_strerror(stream->result);

	ereport(ERROR,
			(errcode(ERRCODE_FDW_ERROR),
			 errmsg("s3_copy_fdw S3 request failed: %s", detail)));
}

static int
s3_copy_copy_read(void *outbuf, int minread, int maxread)
{
	S3CopyStream *stream = active_stream;
	unsigned char *destination = outbuf;
	int total = 0;

	if (stream == NULL)
		ereport(ERROR,
				(errcode(ERRCODE_INTERNAL_ERROR),
				 errmsg("s3_copy_fdw COPY callback has no active stream")));

	while (total < minread)
	{
		size_t consumed;
		int running = 0;
		CURLMcode mcode;

		consumed = s3_copy_stream_consume(stream, destination + total,
										  (size_t) (maxread - total));
		total += (int) consumed;
		if (total >= minread || total == maxread)
			break;

		if (stream->done)
		{
			if (stream->result != CURLE_OK)
				s3_copy_transfer_error(stream);
			break;
		}

		if (stream->paused && stream->capacity - stream->length >= CURL_MAX_WRITE_SIZE)
		{
			stream->paused = false;
			s3_copy_curl_check(curl_easy_pause(stream->easy, CURLPAUSE_CONT),
							 "resuming transfer");
		}

		mcode = curl_multi_perform(stream->multi, &running);
		s3_copy_multi_check(mcode, "performing transfer");
		s3_copy_stream_messages(stream);

		if (stream->length == 0 && !stream->done)
		{
			int descriptors = 0;
			s3_copy_multi_check(curl_multi_poll(stream->multi, NULL, 0,
										  S3_COPY_POLL_TIMEOUT_MS, &descriptors),
							  "waiting for transfer");
		}

		CHECK_FOR_INTERRUPTS();
	}

	return total;
}

static void
s3_copy_start_scan(S3CopyExecutionState *festate, Relation relation)
{
	PG_TRY();
	{
		s3_copy_stream_open(&festate->stream, &festate->options);
		festate->cstate = BeginCopyFrom(NULL,
									 relation,
									 NULL,
									 NULL,
									 false,
									 s3_copy_copy_read,
									 NIL,
									 festate->options.copy_options);
	}
	PG_CATCH();
	{
		s3_copy_stop_scan(festate);
		PG_RE_THROW();
	}
	PG_END_TRY();
}

static void
s3_copyBeginForeignScan(ForeignScanState *node, int eflags)
{
	S3CopyExecutionState *festate;

	if (eflags & EXEC_FLAG_EXPLAIN_ONLY)
		return;

	festate = MemoryContextAllocZero(node->ss.ps.state->es_query_cxt,
									  sizeof(*festate));
	festate->cleanup_callback.func = s3_copy_cleanup_callback;
	festate->cleanup_callback.arg = festate;
	MemoryContextRegisterResetCallback(node->ss.ps.state->es_query_cxt,
									   &festate->cleanup_callback);
	s3_copy_get_options(RelationGetRelid(node->ss.ss_currentRelation),
					   &festate->options);
	s3_copy_add_force_null_option(&festate->options,
							  node->ss.ss_currentRelation);
	festate->estate = CreateExecutorState();
	festate->econtext = GetPerTupleExprContext(festate->estate);
	s3_copy_start_scan(festate, node->ss.ss_currentRelation);
	node->fdw_state = festate;
}

static TupleTableSlot *
s3_copyIterateForeignScan(ForeignScanState *node)
{
	S3CopyExecutionState *festate = node->fdw_state;
	TupleTableSlot *slot = node->ss.ss_ScanTupleSlot;
	MemoryContext oldcontext = CurrentMemoryContext;
	ErrorContextCallback errcallback;
	S3CopyStream *previous_stream = active_stream;
	bool found = false;

	errcallback.callback = CopyFromErrorCallback;
	errcallback.arg = festate->cstate;
	errcallback.previous = error_context_stack;
	error_context_stack = &errcallback;

	PG_TRY();
	{
		ResetExprContext(festate->econtext);
		MemoryContextSwitchTo(festate->econtext->ecxt_per_tuple_memory);
		ExecClearTuple(slot);

		active_stream = &festate->stream;
		found = NextCopyFrom(festate->cstate, festate->econtext,
						 slot->tts_values, slot->tts_isnull);
		active_stream = previous_stream;
	}
	PG_CATCH();
	{
		active_stream = previous_stream;
		error_context_stack = errcallback.previous;
		MemoryContextSwitchTo(oldcontext);
		s3_copy_release_execution(festate);
		PG_RE_THROW();
	}
	PG_END_TRY();

	MemoryContextSwitchTo(oldcontext);
	error_context_stack = errcallback.previous;

	if (found)
		ExecStoreVirtualTuple(slot);

	return slot;
}

static void
s3_copyReScanForeignScan(ForeignScanState *node)
{
	S3CopyExecutionState *festate = node->fdw_state;

	s3_copy_stop_scan(festate);
	s3_copy_start_scan(festate, node->ss.ss_currentRelation);
}

static void
s3_copyEndForeignScan(ForeignScanState *node)
{
	S3CopyExecutionState *festate = node->fdw_state;

	if (festate == NULL)
		return;

	s3_copy_release_execution(festate);
	node->fdw_state = NULL;
}

static void
s3_copyExplainForeignScan(ForeignScanState *node, ExplainState *es)
{
	S3CopyOptions options;
	char *uri;

	s3_copy_get_options(RelationGetRelid(node->ss.ss_currentRelation), &options);
	uri = psprintf("s3://%s/%s", options.bucket, options.key);
	ExplainPropertyText("S3 Object", uri, es);
}
