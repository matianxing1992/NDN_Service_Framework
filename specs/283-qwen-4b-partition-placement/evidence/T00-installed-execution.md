# Installed execution check (outside the checkout, minimal environment)

2026-12-11. Ran the installed ops entry from `/tmp` with `env -i` (only HOME and
PATH), so no source tree, no `LD_LIBRARY_PATH`, no `PYTHONPATH`, no developer
environment leak:

```
cd /tmp
env -i HOME=/root PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
  /opt/onnxruntime/ndnsf-283/bin/ndnsf-di cluster up \
  --config /var/lib/spec283/tp3/deployment.json --timeout 600 --timing
```

Result: exit 0, `status=COMPLETE`, requester wall 115.3 s, three-provider TP-3.
The run resolved the installed prefix libraries (ORT from
`/opt/onnxruntime-1.26.0` via `ld.so.conf.d`), the sealed asset and the shared
source cache by absolute path, which is the intended deployment contract.

This closes the "installed entry works outside the checkout" part of T00; it
does not re-qualify numerics (the token parity evidence remains the T01 record).
