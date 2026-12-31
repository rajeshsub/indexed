Status: Accepted

# 0020. Deleted entries are reclaimed while `indexed` runs

## Context

An entry removed from the index is only marked deleted. ADR-0007 decided on 2026-09-18 that
nothing but a rebuild frees those entries, because the 48-hour reindex interval bounds the
growth. It doesn't bound it in practice: the bound is a time, and the rate is up to whatever
runs on the machine. Creating and deleting 554,000 files took the helper from 5 MB to 311 MB
in half a minute (measured), any local account can do that in a folder that is indexed,
and with "Manual only" there is no reindex at all.

Constraint: a search must not wait noticeably. Removal happens under the lock that searches
share, and copying a million live entries takes a few hundred milliseconds.

## Options

| Option | Fits when | Cost now | Cost to reverse | Trade-off |
|--------|-----------|----------|-----------------|-----------|
| a. Copy the live entries once the deleted ones outnumber them and number at least 65,536 | Growth has to be bounded at little average cost | Low: one copy function | Low | A rare pause of one copy |
| b. Reuse deleted slots | Pauses of any length are unacceptable | High: path bytes vary in length, results hold positions | Medium | Fragmentation |
| c. Rebuild early past a limit | Rebuilds are cheap | Low | Low | A program that churns files makes the machine rescan again and again |

## Decision

Option a, in `IndexStore`, after each change. The copy costs less than the deletions that
led to it, so the cost per deletion stays constant, and the pool holds at most about twice
the live entries, or 65,536 deleted ones in a small index. This replaces the reclamation
policy of ADR-0007; the rest of that ADR stands.

## Consequences

- Memory follows the number of files that exist, not the number that ever did.
- A folder removed from a large index can take one copy longer.

Checked by `IndexStore.DeletedEntriesAreReclaimedOnceTheyOutnumberTheLiveOnes` and
`IndexStore.FewDeletionsInALargeIndexAreNotReclaimed`.

## Revisit when

- The copy shows up as a pause: `UiStallDetector` logs one, or the latency test fails.
