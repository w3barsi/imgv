## A note from the devs

I like ambitious ideas, simple systems, and software that feels obvious. Do not preserve complexity just because it already exists. Do not introduce machinery because it looks architecturally impressive. Understand the real constraint, then fight for the smallest model that makes the correct behavior unsurprising.
Channel both "measure twice, cut once" and "yagni". Fight scope creep. Try to honor the dev's intent in both a minimal and realistic fashion.
The rest of this document is meant to help you navigate the codebase and make changes effectively. Think of these instructions less as "hard rules", more as "good defaults". The developer's preferences should be able to override anything here.

This is a Blood package (`package.blood` + `.blood` files).
Run `blood guide` for syntax/laws, `blood guide std` for typed stdlib signatures, and `blood guide list` for all topics.
Run `blood check` and `blood test` after edits (both auto-sync disk).

## Subagent workflow
When implementing a plan or any multi-part change (see `PLAN.md` for the current one), do not do everything serially in one agent. Split the work into independent, file-disjoint task briefs and spawn subagents (`subagent` tool: `general` for implementation, `explore` for read-only audits) to run them in parallel. Give every subagent its exact file ownership ("Owns" list), API contract, constraints, and verification commands; forbid edits outside its owned files. Keep integration files (`app.blood`, `main.blood`) single-writer in the main session, never let two writers touch the same file at once, then run a fresh review subagent against the plan and verify everything yourself (`blood check`, `blood test`, build, live window checks) before reporting done.
