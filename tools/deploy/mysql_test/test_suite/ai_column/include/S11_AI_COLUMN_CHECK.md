# AI column local verification

The five upstream `.test` / `.result` pairs and `ai_column_mock.py` are unchanged.
They cover DDL, native DML and rollback, grouped publication, retry/strict reads,
and transactional HNSW/VSAG invalidation.

Additional checks (run inside the build container against a disposable database):

```sh
python3 tools/deploy/mysql_test/test_suite/ai_column/include/s11_fault_mock.py --port 19125 --output /tmp/s11-fault-events.jsonl
# In another shell, with a native seekdb instance listening on 28941:
python3 tools/deploy/mysql_test/test_suite/ai_column/include/s11_extended.py --port 28941 --output /tmp/s11-extended
```

The supplemental suite checks mixed success/failure publication, exact bounded
request counts for 429 / 500 / lost responses, malformed or oversized results,
ADD backfill, MODIFY, CREATE TABLE LIKE, deletion/reinsertion, implicit INSERT
column lists, optimized strict queries, invalid definitions, DROP cleanup and
text containing quotes, Unicode and newlines. It saves SQL and HTTP evidence.
The fixture's GET control endpoint clears its local counters only while idle.

Implementation notes:

- A visible result column carries a serialized definition in `__all_column`.
  Three hidden columns record row state, request identity and definition digest.
- Native row preparation invalidates dependent results before index evaluation.
  Native successful-write callbacks capture immutable request payloads using the
  business session's transaction. An outer rollback also rolls back its jobs.
- Two background workers claim committed `__all_ai_column_task` rows using an
  owner token and a lease. They use the existing configured model/providers.
  After a restart, running jobs from the old process can be reclaimed.
- Results are validated and staged before one row/group is published. Row
  request identity and column schema version guard publication. Terminal jobs
  are deleted in the publication transaction; failures remain visible as NULL.
- Strict reads retain referenced AI column IDs in the physical plan and check
  every execution, including cached or optimized plans, inside its transaction.
- Derived vector helper columns are recalculated after invalidation; ordinary
  vector index update/rollback paths perform the physical index maintenance.

Limits: use a fresh data directory for this schema extension. No migration of an
older database's system tables is supplied. Scheduling currently has two workers,
a five-second HTTP timeout and one-second retry delay, rather than configurable
per-endpoint quotas. Input expressions support a bounded set of deterministic
built-ins, including CONCAT, AI_PROMPT, JSON functions, casts and common text /
numeric functions; subqueries, variables, nondeterminism and AI dependencies are
rejected. External requests are at least once across a crash or a lost response;
publication is protected against stale responses. These tests are local evidence,
not an official contest score or the full upstream CI suite.
