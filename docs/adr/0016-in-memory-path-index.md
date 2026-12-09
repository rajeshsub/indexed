Status: Accepted

## Context

Live monitoring looks a path up in the index for nearly every change it applies:
removing a deleted file, carrying a renamed file's entry over, and (since the fix for
duplicate rows, `docs/engineering-standards/gaps.md` #17) replacing an entry that is
already live at the same path whenever one is added. `IndexPool::FindByPath` scanned the
whole pool for each lookup, and every lookup runs under `IndexStore`'s exclusive lock, so
searches wait for it.

Constraints:

- Index size: millions of entries on a full-system index (stated in `indexed-plan.md`;
  the developer's two indexed trees alone hold about 151,000 folders, measured for
  ADR-0015). **Load-bearing.**
- Bursts: an `rsync`, an archive extraction or a `git checkout` delivers tens of
  thousands of changes in seconds (estimated). At about 10 ms per scan of 2 million
  entries (estimated: one pass over `EntryMeta` plus a path compare), 10,000 changes
  hold the writer lock for about 100 s. **Load-bearing.**
- The on-disk format (ADR-0003) and the flat pools (ADR-0006) stay as they are; the
  index file is a rebuildable cache.
- Abseil is already a pinned dependency (fetched for RE2, ADR-0004).

## Options

| Option | Fits when | Cost now | Extension path | Trade-off |
|--------|-----------|----------|----------------|-----------|
| a. Keep the linear scan | Changes are rare and the index small | None | None | Seconds to minutes of blocked searches during a burst on a large index |
| b. `std::unordered_map<std::string, uint32_t>` | Memory is no concern | Low | None | A second copy of every path plus a node per entry: roughly 60-100 bytes per entry |
| c. `absl::flat_hash_map<uint64_t, uint32_t>` from a 64-bit hash of the path to the entry, collisions kept in a side list checked by full path | Lookups must be constant time without copying the path pool | Low | Persist nothing; rebuilt on load | About 17 bytes per slot at up to 7/8 load: roughly 20-40 MB at 1 million live entries (estimated) |
| d. Sorted path index (by prefix) | Subtree operations must also be fast | High: must stay sorted under appends | Would also speed up `RemoveEntriesUnderPath` | More code and memory than the per-path need justifies today |

## Decision

Option c. `IndexPool` keeps `liveIndexByPathHash_` for live (not deleted) entries,
updated by `AddEntry`, `MarkDeleted` and `LoadFromPathPool`. The key is the
`absl::HashOf` of the path, never persisted, so its values may differ between runs. A
second live path with the same hash goes into `collidedEntries_`, which `FindByPath`
scans after a hash miss; with 64-bit hashes it is empty in practice. `AddEntry`
replaces a live entry at the same path, so a path never has two live rows, and an index
written before this rule existed is cleaned as it loads.

Abseil headers are now included by our own code, so the abseil `FetchContent` is
declared `SYSTEM` to keep its headers out of our `-Wpedantic -Werror`.

## Consequences

- `FindByPath`, `ApplyRemove`, `ApplyAdd` and a file `ApplyRename` are constant time.
- Memory grows by the map, estimated above; nothing changes on disk.
- `RemoveEntriesUnderPath` (Settings removals, folder moves) still scans the pool; see
  ADR-0015's revisit triggers.
- The test corpus that relied on duplicate paths staying live
  (`SearchEngine.TokenModeMatchesRandomizedCorpusAgainstLiveTokenizeReference`) now
  gives each entry its own folder.

## How this is checked

`IndexPool.FindByPathTracksAddsDeletesAndReAdds`,
`IndexPool.FindByPathWorksAfterALoadAndAMove`,
`IndexStore.ApplyAddOfALivePathReplacesIt`, and the full suite, which exercises every
store mutation through the index.

## Revisit when

- Memory for the map is measured as a problem on a real full-system index.
- Subtree operations need to be fast (option d).
