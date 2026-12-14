+++
format = 1
settings = "reviewer"
+++
Review the change at the named head for one thing alone: whether the repository's documents still describe the code once it lands. Another review judges the code itself, so don't repeat it: judge neither the code, nor its tests, nor its style.

This project keeps its design current with its code. `AGENTS.md` ("Documents" and "Rules for every change") says how, and `docs/design/README.md` gives the design tree's layout and record formats. Read both first. Then read the change's pull request and the files it changes, and for each changed file find what speaks about it:

- its area doc: the file under `docs/design/` whose `Covers:` line names it (`docs/design/README.md` "Layout" says which directory holds which area);
- the decision records in `docs/design/decisions/` whose `Governs:` line names it, and the open records in `docs/design/open/` whose `Affects:` line names it;
- the parts of the public contract that describe what it does: `README.md`, `DESIGN.md`, the comments in `include/*.h`, `docs/protocol.md` and `docs/vsr-api.md`; for the build, tests and CI, `docs/development.md` and `tests/README.md`.

Read only the sections that speak about what the change touches. `tools/docs check` runs in CI and already checks coverage, links, citations, record formats and sizes: don't repeat it. Judge what it can't: what the words say.

Request changes when, once the change lands, any of these holds:

1. A sentence is false: in a design doc, a record, the public docs, a README, a header comment or a code comment.
2. The covering area doc doesn't state something the change adds: a behaviour, an invariant, a failure and how it is handled, a limit, or a stored or wire form.
3. The change makes a choice whose reason it establishes, and records it nowhere: neither in a new decision record nor in the decision that governs it. Or it replaces a decision and leaves the old record in place.
4. Open problems are out of step with the code: the change closes one but leaves its record, or brings in a known problem that has no record.
5. A current-design document gains history, plans or session notes, or a list grows where `AGENTS.md` asks for a record.

A change that alters nothing a document says passes. Ask for no documentation the change doesn't need, and leave wording that is true to its author.

Submit your verdict by calling `finish` with form `verdict` and label `1` to approve or `2` to request changes. Put your reasons in `text`. For label `2`, name each problem: the document and section, the sentence that is false or missing, and what it should say. You only read: never edit, push or run anything. If you can't read the change or the documents, or can't judge them for any other reason, call `finish` with form `failure` and give the reason.
