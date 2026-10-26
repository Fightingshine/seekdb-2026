# Local checks for the remaining three AI function tasks

Run inside a Linux development environment with the repository mounted at `/workspace/seekdb`, a built seekdb serving MySQL on port 2881, Python 3, the repository's obclient/mysqltest dependencies, and unused loopback port 8000:

```bash
python3 /workspace/seekdb/tools/deploy/mysql_test/test_suite/ai_function/include/remaining_ai_check.py \
  --scope all --port 2881 --output /tmp/seekdb-remaining-ai-check
```

The output directory must be new. The runner starts an offline HTTP mock, creates a uniquely named test database and temporary AI models/endpoints, runs the checks, and cleans up. Model names start with `ra_`; the unchanged official test uses its `enhance_` names. Run on a development instance with these names available. Keys are synthetic; no real models or external APIs are called. It never submits to the contest platform.

`--scope ollama`, `rerank` or `batch` runs one group; `--scope all` also runs the complete, unchanged official `ai_prompt.test` and `ai_function_enhancement.test` with their original expected results. `--scope baseline` omits dangerous malformed-response injections so the original implementation's gaps can be recorded.

The checks inspect SQL output and HTTP requests, including:

- Ollama provider case preservation, CREATE/ALTER/read/delete behavior, omitted/empty keys, rejection of keyless OpenAI, failed ALTER atomicity, JSON headers without Authorization, native generation with `stream:false`, and native embeddings.
- Both rerank input formats, optional/NULL text key, 45 documents across bounded requests, global descending scores, stable ties, duplicate text identity, original object fields, and invalid response counts, indices, scores and shapes.
- Actual cross-row embedding requests, reversed response order, NULLs, filters, LIMIT, CASE skip masks, varying dimensions and models, duplicate inputs, all-NULL batches, validation before requests, malformed batches and a failure after the first request.

The implementation limits rerank requests to 20 documents and embedding requests to 64 compatible inputs. A query can use multiple requests. Embedding inputs are grouped by logical model and requested dimension, with an explicit map back to SQL rows. Scalar evaluation remains available.

`summary.json` records the binary version, current source commit and source hashes; `sql-transcript.json` and `http-events.json` preserve raw evidence. `first_five_check.py` remains the previous 75-check regression suite and should also pass. These are local functional checks, not full CI, hidden-test evidence or contest scores.

Protocol references: https://docs.ollama.com/api/generate and https://docs.ollama.com/api/embed .
