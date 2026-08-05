R"(
## Local write-back store

`local-writeback` is a daemon-only experimental local store. Filesystem data is
written synchronously, while validated path metadata is published through a
daemon-wide broker and committed by one background SQLite writer. Enable it
with `experimental-features = write-back-store` and configure the daemon's
`store` setting with the `local-writeback://` scheme.

Opening this store directly is intentionally rejected: the daemon must first
inject its private authenticated broker endpoint.
)"
