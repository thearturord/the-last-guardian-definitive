# Native renderer investigations

## Investigate database leads before replay

For every new renderer discrepancy, regression, unexplained cost or unknown engine behaviour, consult the project knowledge base before choosing a test, adding instrumentation or changing the implementation. Apply this across passes, including timing and synchronization. Reuse an existing investigation when its evidence covers the same question.

1. Record the symptom, pass, build, mode, frame and expected result where available. Query the workspace's `kb/engine.db` read-only. Search `findings` and `notes` for prior results, corrections, rejected explanations and owner decisions. Follow relevant `functions`, `xrefs`, `fields` and `datarefs` to identify producers, consumers, side effects and when data can change. Search by behaviour and resource role as well as IDs. Guest addresses can change between runs.
2. Rank plausible leads. For each, state what would distinguish it from the alternatives. Check current code and saved evidence, then use targeted offline replay or a negative control where useful. A database entry, a similar depth value or a passing replay alone cannot establish the cause. Rule out a lead only when the check actually covers the failing condition.
3. Before requesting or using a live launch, exhaust relevant leads testable with existing evidence. Record any remaining uncertainty, the missing observation and how the proposed short test distinguishes the alternatives. If the DB is unavailable or has no relevant hits, record that explicitly and continue with available evidence. Follow existing launch approvals, budgets and replay gates.
4. Record the investigation in the relevant plan or ownership ledger. Use one row per lead with **DB key or search terms | prediction | code or capture checked | supported, ruled out or open | next discriminating check**. Preserve raw differences and owner decisions. Back up the local database before adding results or correcting old claims. Revisit open leads when new evidence arrives.

The shared workspace keeps the roadmap under `native plan/MASTER-ROADMAP.md` and the database alongside that directory, outside the Git worktree.
