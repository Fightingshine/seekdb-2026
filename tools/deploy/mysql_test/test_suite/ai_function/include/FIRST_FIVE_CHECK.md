# Local checks for AI_PROMPT, single-row AI_EMBED and AI_COMPLETE

This runner supplements the official competition tests with an offline OpenAI-compatible mock. It does not submit to the competition platform, use a real model, or calculate a contest score.

Prerequisites: a running seekdb instance accessible as local root, the built obclient/mysqltest clients under `deps/3rd/u01/obclient/bin/`, Python 3, and an unused loopback port 8000. Run inside the development container with its source mounted at `/workspace/seekdb`:

```bash
python3 /workspace/seekdb/tools/deploy/mysql_test/test_suite/ai_function/include/first_five_check.py \
  --port 2881 --output /tmp/seekdb-ai-check
```

The runner creates and removes a test database and temporary AI models (`ff_complete`, `ff_embed`, `enhance_complete`, `enhance_embed`) and their endpoints. Use a development instance without these model names already in use. It writes `summary.json`, `sql-transcript.json`, `http-events.json`, and mysqltest logs to the output directory. Mock requests use synthetic keys.

Coverage includes:

- The full, unchanged official `ai_prompt.test` and its expected result.
- The unchanged AI_PROMPT, AI_COMPLETE and single-row AI_EMBED sections extracted from `ai_function_enhancement.test`, with matching expected-result sections. The other three AI subtasks are outside this runner's scope.
- JSON arrays/objects, repeated placeholders, nested prompts, invalid and overflowing indices, Unicode/escaping, and TEXT/LONGTEXT data above normal inline lengths.
- Plain and structured prompts, omitted/NULL/string/native JSON config, actual HTTP configuration forwarding, exact text output, and malformed or empty responses.
- Default/explicit embedding dimensions, integer range validation before any request, NULL propagation and multirow order, malformed response structures, vector values and lengths, and HTTP/JSON failures.

Official test files and result files are never rewritten. Their hashes and the current source hashes are recorded with the results. This is local functional evidence, not full CI or hidden-test evidence. Cross-row embedding coalescing, Ollama, reranking, File SQL, AI columns and FTS optimization remain separate tasks.
