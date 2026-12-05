---
name: pllvm Deslop
description: Audit and remove AI-generated code slop from the pllvm C++ compiler and runtime library with parallel audit, independent second review, and parallel fixes while preserving behavior, diagnostics, public interfaces, cache formats, and emitted IR. Use when asked to deslop, clean up agent-written code, remove dead or duplicated code, shrink speculative abstractions, or review a commit range. Defaults to a read-only audit.
---

# pllvm Deslop

Deslop is semantic subtraction: remove code and ceremony that no current
contract needs. It is not a formatter, a linter, or a general refactor. Slop is
judged by structure, not by who wrote the code. An empty audit is a valid
result; do not manufacture cleanup to justify the pass.

The procedure has three mandatory stages:

1. **Parallel audit** — split the scope into disjoint partitions and audit them
   concurrently.
2. **Independent second review** — a different worker re-checks every finding,
   every reference, and every proposed action.
3. **Parallel fix** — after the second review, fix the `change` findings in
   disjoint worktrees and integrate the commits serially.

No stage may be skipped. If the host has no parallel workers, run the roles
sequentially in separate contexts; never collapse the auditor and the reviewer
into one pass.

## Invocation

This is a portable procedure. Do not require a host-specific mention prefix or
command spelling. Read the request for the mode and scope; otherwise default to
`audit` and the current diff.

## Modes

- **Audit** (default): stages 1 and 2 only. Read-only. Produce the merged
  evidence table and stop. Builds and searches are allowed; tracked files must
  not change and nothing is committed.
- **Apply**: stages 1 through 3, then integration and the integrated diff
  review. Apply never skips the audit or the second review.
- **Scope**:
  - `diff` (default): the user-specified commit range; otherwise the dirty
    worktree (`git diff HEAD`); if the worktree is clean, the last commit.
  - `path`: only the paths the user names.
  - `all`: repository-wide audit; never auto-apply repository-wide.

If the scope or the base commit is ambiguous, ask one question with concrete
options and a recommendation before inspecting further. Record the exact scope
in the report.

## Roles and parallelism

| Role | Edits code | Responsibility |
| --- | --- | --- |
| Orchestrator | integration only | scope, partition, spawn workers, merge ledgers, finalize the change list, integrate, final checks |
| Auditor | no | one disjoint partition, evidence ledger |
| Reviewer | no | independent re-check of findings from a different partition |
| Fixer | yes, own worktree | `change` findings only, cluster checks, commit |
| Diff reviewer | no | integrated diff against the change plan |

Parallelism rules:

- The orchestrator is the only worker that creates worktrees or spawns
  workers. Workers must not spawn further workers, create worktrees, or split
  their assignment.
- Partition by disjoint file sets. A file belongs to exactly one audit
  partition and exactly one fix cluster.
- No two writers edit the same file, generated artifact, public interface, or
  build manifest at the same time.
- Shared manifests such as `CMakeLists.txt`, TableGen source lists, and public
  headers are owned by one cluster or updated by the orchestrator during
  integration. They are not concurrent edit targets.
- Bound concurrency to the host's capacity. More workers than disjoint
  partitions add coordination cost, not throughput.
- Leave integrated worktrees in place unless the user asks to remove them.
  Never force-remove a worktree with uncommitted changes.

## Non-negotiables

1. Preserve behavior. A cleanup that changes output, diagnostics, control flow,
   or ownership is a bug fix or a redesign, not a deslop.
2. Preserve contracts:
   - public headers under `include/pllvm/`
   - diagnostic IDs, text, notes, fix-its, and the construct they point to;
     line shifts caused by deleting surrounding lines are expected
   - parse-tree node kinds and SemIR/IR shape
   - module interface format, cache keys, and cache contents
   - ABI lowering, calling conventions, visibility, language linkage,
     `extern "C"` boundaries, and the shipped `library/`
   - CLI options and their TableGen definitions
   - tests and documented behavior
3. Never remove validation at an external boundary: user input, files,
   environment, C APIs, JIT, deserialization, CLI, target triples.
4. Never remove an `assert` or `llvm_unreachable` that marks an internal
   invariant just because it looks redundant.
5. Do not install, download, or add new tools. Use the provisioned toolchain
   and checked-in scripts only.
6. Do not edit generated files or vendored code, and do not commit anything
   under `build/` or `work/`.
7. Do not mix cleanup with feature work, bug fixes, renames, or reformatting.
8. Follow `AGENTS.md`; it wins over this skill when they disagree.

## Workflow

### Phase 0: Freeze scope, baseline, and partitions

Run and record:

```sh
git status --short
git rev-parse --short HEAD
```

Never start apply mode on a dirty tree with unrelated changes. If the tree is
dirty, confirm which paths belong to the deslop scope and leave the rest alone.

For apply mode, establish a green baseline before any worker starts:

```sh
cmake --preset dev
cmake --build --preset dev --parallel
ctest --preset dev --output-on-failure
cmake --build --preset dev --target check-pllvm
```

If the baseline is red, stop and report it; do not hide a pre-existing failure
inside a cleanup commit.

Partition the scope before spawning workers:

- Default to component boundaries: `Parse`, `Sema`, `IR`, `Meta`, `CodeGen`,
  `Driver`, `Support`, `Syntax`, `SemIR`, `tools`, `library`, `test`, and
  `unittests`.
- For `diff` scope, assign each changed file to exactly one partition.
- Keep a public header in the same partition as its implementation.
- Put build manifests in a dedicated cross-cutting partition or assign them to
  the orchestrator.
- A cross-partition duplicate is handled by a separate cross-cutting pass after
  the per-partition ledgers are merged, not by two auditors editing the same
  finding.

Use `work/deslop/` for scratch ledgers and reports. Never commit that directory.

### Phase 1: Parallel audit

Spawn one auditor per partition. Every auditor gets a self-contained prompt
with:

- the exact scope and partition
- the owned paths and explicit exclusions
- the ledger format
- the rule that the audit is read-only
- the rule that the auditor must not fix, refactor, or expand scope
- the requirement to search the whole repository for every symbol
- the keep boundaries from this skill

Each auditor returns one ledger row per candidate:

| Field | Meaning |
| --- | --- |
| ID | Stable partition-local ID |
| Location | `path:line` |
| Finding | What looks like slop |
| Evidence | Search results, duplicate sites, unused option, etc. |
| Contract | Public API, diagnostic, IR, ABI, cache, test, or none |
| Proposed action | Delete, inline, merge, replace, or keep |
| Verification | Commands or tests that prove the action |

Auditor rules:

- Read the changed files and enough surrounding code to understand contracts.
  Do not judge a hunk in isolation.
- Search tracked files with `git grep`; include untracked files in scope with
  the editor search or `rg` when available.
- Do not treat a compiler warning or a linter finding as a verdict.
- Do not edit during inventory.
- Report a candidate as `keep` when the contract is unclear.
- Report cross-partition duplicates with both locations so the orchestrator can
  merge them.
- Stop at the partition boundary; do not audit another partition's files.

After the parallel audit, run a cross-cutting pass over the merged ledgers to
find duplicates, conflicting actions, and findings that span partitions. The
orchestrator owns this pass or assigns it to a dedicated auditor.

### Phase 2: Independent second review

Assign every partition's ledger to a reviewer that did not audit that
partition. Rotate reviewers when there are several partitions; use a separate
reviewer context when there is only one.

The reviewer must not trust the auditor's evidence. For every row, the reviewer
must:

1. Re-run the reference search, including virtual interfaces, callbacks, ADL,
   template specializations, string-based dispatch, serialization, exported C
   symbols, and JIT-visible names.
2. Verify the stated contract and the proposed action, not only the finding.
3. Check whether the action creates a duplicate, a new abstraction, or a
   cross-partition conflict.
4. Check whether a test, diagnostic, IR shape, cache key, ABI boundary, or
   public header is affected.
5. Assign one verdict: `change` or `keep`.

Reviewer rules:

- The reviewer is read-only. It does not fix code or rewrite the ledger.
- The reviewer checks every row, not a sample.
- A `change` verdict names the evidence and the verification that must pass.
- A `keep` verdict explains why no change is needed: the finding is wrong, the
  code is required, the evidence is insufficient, or the action is out of
  scope.
- If a finding duplicates another, review the surviving row and note the
  duplicate ID; the orchestrator merges it.
- The reviewer may report a missed candidate to the orchestrator. It enters a
  new audit row and must be reviewed by a different worker before it can be
  `change`.

The orchestrator merges the reviewed ledgers, removes duplicates, resolves
conflicting actions, and produces one plan:

- **Change**: findings that need change.
- **Keep**: findings that need no change, with the reason.

In audit mode, stop here and report. In apply mode, apply every `change`
finding that stays within the agreed scope and does not cross a keep boundary.
A keep boundary means the finding is `keep` for this pass unless the user
expands the scope.

### Phase 3: Parallel fix

Group the `change` findings into fix clusters with disjoint file sets:

- One cluster per component or one coherent behavior.
- If two findings touch the same file, put them in the same cluster or
  serialize them.
- Keep shared manifests out of concurrent clusters. Assign them to one cluster
  or let the orchestrator update them during integration.
- Do not create a cluster that depends on another cluster's uncommitted
  changes. If the dependency is real, merge the clusters.

For each cluster, the orchestrator creates one worktree and spawns one fixer.
The fixer prompt must include:

- the change finding IDs and nothing else
- the owned paths
- the worktree path
- the exact checks for the component
- the prohibition on re-auditing, adding findings, or changing public contracts
- the requirement to commit in the worktree and not push
- the keep boundaries from this skill

Fixer rules:

1. Re-check references for every symbol you remove.
2. Delete first; only then inline or merge.
3. Update `CMakeLists.txt`, TableGen sources, tests, and documentation only as
   required by the deletion. Ask before editing `library/` or `docs/`.
4. Format changed C++ files with the repository's clang-format hook. Do not
   reformat untouched lines.
5. Build and test the cluster before committing.
6. Commit one logical cluster at a time in the worktree.
7. Report the commit hash, files changed, net line change, checks run, and any
   blocked finding.

A fixer that discovers a new issue records it for the next audit and continues
with the `change` findings; it does not fix the new issue. A fixer that needs a
file outside its owned paths reports the overlap and leaves that finding
unchanged.

### Phase 4: Serial integration and integrated diff review

The orchestrator integrates one worktree at a time:

1. Cherry-pick the cluster commit onto `main`. Do not create merge commits.
2. Resolve shared-manifest changes centrally.
3. Re-run the full checks after every integration:

```sh
cmake --build --preset dev --parallel
ctest --preset dev --output-on-failure
cmake --build --preset dev --target check-pllvm
uv run pre-commit run --files <changed files>
```

4. If a cluster fails, revert that cluster, not the whole pass. Do not weaken a
   test, add a fallback, or suppress a diagnostic to make it pass.
5. Do not push. Do not force push.

After all clusters are integrated, assign an independent diff reviewer. The
reviewer compares the integrated diff with the change plan and checks:

- every change maps to a `change` finding
- no public header, diagnostic, IR, ABI, cache, or interface change slipped in
- no test was deleted or weakened
- no scratch file, debug output, or unrelated formatting remains
- no new abstraction, dependency, or tool was added
- the full build, `ctest`, and `check-pllvm` pass

If the diff review finds a problem, fix or revert it before the final report.

### Phase 5: Report and commit

The audit report is the merged table plus two lists:

- **Change**: findings that need change.
- **Keep**: findings that need no change, with the reason.

The apply report records each cluster, its commit, its net line change, the
checks that passed, and the integrated diff review verdict. Keep it short; the
diff is the detail. Use this shape:

```text
## Deslop audit

Scope: <range or paths> at <commit>
Partitions: <n>
Baseline: <build and test results>

| # | Location | Finding | Action | Evidence | Decision |
| --- | --- | --- | --- | --- | --- |
| 1 | ... | ... | ... | ... | change |

Change:
- ...

Keep:
- ...
```

An apply report uses the same ledger and adds one entry per integrated cluster:

```text
## Deslop applied

1. [Component] <commit subject>
   Worktree: <path>
   Files: ...
   Net: -<n> lines
   Checks: build, ctest, check-pllvm, pre-commit
   Diff review: passed
```

Commit with an LLVM-style message:

```text
[Component] Remove <thing>

<Why it was slop, what contract stayed intact, and what was run.>
```

Do not push. Do not create merge commits. Do not bypass hooks with
`--no-verify`.

## What counts as slop

### 1. Dead and duplicated code

- Unused functions, types, fields, locals, and includes.
- Commented-out code and `#if 0` blocks with no documented reason.
- Branches that cannot be reached from any current caller.
- Two helpers that do the same thing under different names.
- A second implementation of an operation that already exists in the same
  component.
- A test that duplicates another test's failure domain and cannot fail
  independently.
- Code used only by tests may still be a test seam; keep it unless the test is
  explicitly removed.
- Unused parameters that belong to an interface, callback, ABI, or LLVM
  signature. Keep the signature and report the parameter.

### 2. Speculative generality

- A class, interface, template parameter, or option with one user and no
  current second use.
- A "manager", "context", "helper", or "utils" layer that only forwards calls.
- Hooks for a future backend, target, or language feature that no code sets.
- A virtual interface with one implementation and no test seam.
- A configuration flag that is always the same value.

### 3. Reinvented infrastructure

- Manual string splitting, joining, trimming, or formatting where `StringRef`,
  `Twine`, `SmallString`, or `raw_ostream` fits.
- Hand-written containers or algorithms where `SmallVector`, `DenseMap`,
  `StringMap`, `SetVector`, `llvm::sort`, `llvm::find`, `llvm::enumerate`, or
  `llvm::zip` fits.
- Manual path, file, process, or memory-buffer handling where `llvm::sys` or
  `MemoryBuffer` fits.
- Error codes or booleans where `llvm::Error` or `llvm::Expected` fits.
- A local parser, lexer, or Sema routine replaced by a generic utility that
  does not preserve pllvm semantics. Language-specific algorithms stay.
- `std::string` ownership in core data structures or hot paths where a view
  or `SmallString` is sufficient.

### 4. Defensive scaffolding in trusted paths

- Null, empty, or bounds checks for states that the current call graph makes
  impossible.
- Catch-all recovery that turns an internal bug into a silent fallback.
- Duplicate validation of the same value at every layer.
- A fallback path with no current contract, test, or caller.

This class is where deslop most often breaks a compiler. Keep every check at a
trust boundary and every check that protects an LLVM construction invariant.

### 5. Narrative noise

- Comments that restate the next line or the function name.
- Comments that narrate the edit, the agent, the task, or a past attempt.
- Empty or generic docblocks that add no contract.
- Inconsistent naming that the surrounding file does not use.
- Dead `TODO`, `FIXME`, or `XXX` markers with no owner, issue, or current
  intent.
- Debug output (`errs()`, `dbgs()`, `printf`, temporary timing logs) left in a
  production path.

Keep comments that explain why, record a non-obvious LLVM quirk, or document a
diagnostic or ABI constraint. Do not replace a deleted comment with a new one
that says the same thing.

### 6. Test and verification theater

- Tests that assert an implementation detail instead of behavior.
- Producer-verifies-producer checks with no independent oracle.
- Tests for a feature that no longer exists, left behind after a deletion.
- A broad fallback added only to make a test pass.

Do not delete a test merely because it is inconvenient. Remove a test only
when the behavior it covers is explicitly removed and reviewed.

## Evidence standard

A deletion is justified only when all of these are true:

1. No references remain in `include/`, `lib/`, `tools/`, `unittests/`, `test/`,
   `fuzz/`, `python/`, `library/`, CMake, TableGen, or docs.
2. It is not part of a virtual interface, callback, ADL path, template
   specialization, string-based dispatch, serialization format, exported C
   symbol, or JIT-visible name.
3. It is not a public header or documented API.
4. The full build, `ctest`, and `check-pllvm` pass after removal.
5. No diagnostic, IR, ABI, cache, or interface output changes.

If any item is uncertain, preserve the code and put it in the report. An
auditor's proposed action is not evidence; the reviewer must independently
reproduce the evidence before the finding enters the change list.

## Keep boundaries

A finding that would require one of these changes is `keep` for this pass.
Record the reason and continue with the rest of the pass; do not stop the whole
audit or apply run for one uncertain finding.

- changing a public header or exported symbol
- changing a diagnostic ID, message, note, fix-it, or the construct it targets
- changing parse-tree node kinds, SemIR/IR shape, ABI lowering, cache keys, or
  interface files
- deleting or weakening a test, or editing `library/` or `docs/`
- removing a check whose contract you cannot prove from current callers
- expanding the pass beyond one component or the agreed scope
- adding a dependency, tool, or generated file
- accepting a `change` verdict that the diff reviewer cannot reproduce

Operational conflicts are resolved without crossing a boundary: merge or
serialize clusters that share a file or manifest, and drop a cluster from the
pass if its checks stay red. Do not weaken a check to keep a cluster.

## Definition of done

- Every audit partition has an independent reviewer verdict for every row.
- Every applied finding maps to one `change` cluster and one commit.
- Every fix cluster was integrated serially and passed the full checks.
- `ctest --preset dev` passes.
- `check-pllvm` passes.
- `uv run pre-commit run --files <changed files>` passes.
- The integrated diff review found no edits outside the change plan and no
  contract-changing edits.
- No public API, diagnostic, IR, ABI, cache, or interface change.
- The worktree is clean except for intentionally uncommitted user work.
- The report lists `change` and `keep` findings.
