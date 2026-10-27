# Native local File SQL

File table functions bind a schema and execute through seekdb's native `FUNCTION_TABLE` operator. Filters, expressions, sorting, aggregation, and INNER/LEFT JOIN use the regular SQL planner and executor. No external SQL engine or Python process executes a query.

```sql
SET SESSION enable_file_sql = ON;
SELECT id, name FROM read_csv('/allowed/data.csv', header=true, sample_size=-1);
SELECT * FROM read_json('/allowed/data.jsonl', format='newline_delimited');
SELECT * FROM read_ndjson('/allowed/data.jsonl');
SELECT id FROM read_parquet('/allowed/data.parquet');
SELECT file FROM glob('/allowed/*.csv');
DESCRIBE SELECT * FROM read_csv('/allowed/data.csv');
COPY (SELECT id, name FROM read_csv('/allowed/data.csv') ORDER BY id)
  TO '/allowed/export.csv' (FORMAT csv, HEADER, DELIMITER ',', QUOTE '"', ESCAPE '"', NULLSTR 'NULL');
COPY existing_table TO '/allowed/table.csv' (FORMAT csv, HEADER);
```

`enable_file_sql` defaults to OFF. Paths and options must be literals. CSV options are `header`, `delimiter`/`delim`/`sep`, `quote`, `escape`, `nullstr`, and `sample_size`. Sampling is intentionally restricted to `-1`: CSV and JSONL inference streams over the complete file and execution opens a fresh scan. Empty unquoted CSV fields use the configured NULL marker (empty by default); quoted empty fields remain empty strings. Headerless CSV names start at `column0`; duplicate header names gain `__2`, `__3`, etc.

Types widen deterministically: integer plus floating point becomes DOUBLE; DATE plus DATETIME becomes DATETIME; incompatible types become VARCHAR. Integer overflow is preserved as text, including unsigned Parquet INT64 values beyond the signed BIGINT range. Calendar dates are validated; timestamp precision is inferred up to six fractional digits. All-NULL columns become nullable VARCHAR. JSONL accepts flat objects, forms a first-seen union of keys, fills missing values with NULL, and rejects nested values and duplicate keys. Malformed records report the source file and starting line.

Parquet reads the Footer and streams projected column pages across row groups. Supported primitive storage includes BOOLEAN, INT32/INT64, FLOAT/DOUBLE, BYTE_ARRAY/FIXED_LEN_BYTE_ARRAY, DATE, and timestamps (including INT96). It handles PLAIN and dictionary/RLE encodings, Data Page V1/V2, and NONE, Snappy, GZIP, and ZSTD compression. Nested/repeated fields, external column files, other logical types/encodings/codecs, malformed metadata, invalid indices, and checksum mismatches fail explicitly. `COUNT(*)` needs only row-group metadata; unused columns' data pages are not read.

`secure_file_priv` is enforced after canonicalization, including symlink and directory-boundary checks. `NULL` disables access; an empty setting leaves local paths unrestricted, matching the variable's conventional meaning. Set a nonempty allowed directory for a controlled deployment. Changing the global setting uses an administrative Unix Socket connection. Input descriptors are read-only, regular files only, and their identity, size, modification/change times, and named path are checked during scans and rescans. COPY uses a pinned parent directory, a private temporary file, and atomic no-replace publication; failures remove temporary output and never overwrite an existing target.

Individual records, Parquet pages, and Footer metadata are limited to 16 MiB; schemas to 4,096 columns; projected decoded Parquet pages to 64 MiB; glob matches to 100,000 files. These bounds do not limit the total source-file size. Native SQL operators retain their ordinary memory/spill behavior.

## Verification

Build and start seekdb normally, then run the integration driver against a disposable instance:

```bash
python3 tools/deploy/mysql_test/test_suite/file_sql/include/s10_check.py \
  --port 2881 --socket /path/to/instance/run/sql.sock \
  --output /tmp/file-sql-check --large
```

The driver uses the stdlib and repository clients. It runs the original public `file_sql_basic.test` and expected result without editing either file. Only the platform-specific SSH fixture setup includes are replaced locally with equivalent fixture installation; hashes and this adaptation are recorded in the report.

Additional checks cover native JOIN plans, CSV/JSONL boundaries, independent Apache PyArrow fixtures, nullable columns, multiple row groups, Data Page V2, compression, corrupt selected/unused pages, path escapes, source changes during execution, COPY round trips/failure cleanup, and an input larger than 88 MiB with observer RSS samples. Fixtures can be regenerated using `fixtures/generate.py` with Apache PyArrow 20.0.0 installed in a temporary environment; Arrow is not a server or test-runner dependency.

Public/local passes are separate from hidden tests and platform scores.
