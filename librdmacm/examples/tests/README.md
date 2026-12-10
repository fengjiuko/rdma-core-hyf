# cmtime timing and segment checks

Build the actual examples first, then run the hardware-free checks on Linux:

```sh
cmake --build build --target cmtime cmtime_tcp -j
python3 librdmacm/examples/tests/check_cmtime.py --build build
```

The runner compiles two harnesses that include the actual example sources.
CM checks inject known API and queue delays with a monotonic mock clock.
TCP checks pair two processes over socketpair and mock only verbs resources.
They cover both MR layouts, counts 0/1/2/130, size and protocol mismatches,
registration failures, release counts, and invalid CLI settings. Logs go to
`build/methodology-check`. Hardware latency must be collected separately.
