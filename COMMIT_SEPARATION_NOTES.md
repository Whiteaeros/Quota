# Commit Separation Notes

The feature-flag foundation was added after the already validated baseline was
decomposed into local commits. Those commit hashes are intentionally preserved.

The shared schema-1/3/4/5 parser, recipe-signature compatibility fixture, and
startup parser self-test therefore live in baseline commit `ebd94e9` together
with accepted-flow persistence rather than in an earlier standalone
`SCHEMA_GATE` commit.

This is an accepted ordering deviation. Runtime and compile-time flags are the
primary removal mechanism for current and future features. Reverting accepted
flow itself would require manually retaining the shared parser portions needed
by stock and electricity consumers. If that low-probability revert becomes
necessary, reconstructing the still-unpushed local history remains possible.
