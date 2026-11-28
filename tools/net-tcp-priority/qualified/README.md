# Qualified source transitions

`../test-selected-policy.py` pins the exact bytes of the sources that the
selected TCP component was reviewed against. A later change to one of those
sources is admitted only as a pinned, reversible transition: a `*.patch` here
holds its exact delta, a `*.json` receipt holds the baseline commit and the
digests of both endpoints, and the policy reverses the patch before it runs
every older check on the bytes that check reviewed. These files are source
identity only; none of them qualifies native or Windows execution.

## Native P0 transition (`native-p0-source.*`)

The sources listed in `NATIVE_P0_PATHS` of the policy differ from their
baseline on main by `native-p0-source.patch`. After a reviewed change to any
of them, regenerate the patch and receipt and update the policy's pin:

    python3 tools/net-tcp-priority/qualified/regenerate-native-p0-source.py
    python3 tools/net-tcp-priority/test-selected-policy.py --selftest

Pass a commit as the only argument to move the baseline, which is needed only
when main itself changed one of these sources and was merged into the branch.
The script computes digests; it does not review anything. Read the regenerated
patch as the source change it is. `test-vector-policy.py`, which CI runs, also
runs the negative controls of this transition.
