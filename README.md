
C (gnu11) discord bot using [concord-lib](https://cogmasters.github.io/concord/)

built by default against x86_64 gnu11 but is extensible to ARMv7

---

## dependencies:
`libcurl` `concord` [cJSON](https://github.com/DaveGamble/cJSON) `sqlite3` `sys/wait`

---

---

## +gpt (local Qwen3 1.7B):

`+gpt` talks to a [llama.cpp](https://github.com/ggml-org/llama.cpp) server on the same machine, no api key needed. It runs as its own container and needs ~2.5GB of free memory:

```
docker compose -f deploy/docker-compose.yml up -d
```

The first start downloads the model (1.28GB). It listens on `127.0.0.1:8081`, so the bot has to run on the host network.

Optional `settings.json` keys: `local_url` and `local_model` to use another OpenAI-compatible server, `anthropic_api_key` and `anthropic_model` for `+gpt1`.

---

## Unit service:

Only requires: ```
[Install] 
WantedBy=multi-user.target```

rest is preference
