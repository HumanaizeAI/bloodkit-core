This is a Blood package (`package.blood` + `.blood` files).
Run `blood guide` for syntax/laws, `blood guide std` for typed stdlib signatures, and `blood guide list` for all topics.
Run `blood check` and `blood test` after edits (both auto-sync disk).

Use the pinned pstack before changes. Run python3 scripts/update_pstack.py fetch --dest .pstack/plugin
from the root and read .pstack/plugin/skills/poteto-mode/SKILL.md and the relevant playbook.
Only scripts/update_pstack.py may update pstack. Run scripts/ci before every push.
Add a deterministic regression test for each bug. Use injected clocks, synthetic packets
and local fixtures. Keep full tests offline, no sleeps or live credentials. Performance
measurements are separate from correctness tests. Never advertise benchmark results as
customer savings. Use only synthetic calls on loopback for tests.
