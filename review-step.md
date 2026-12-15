# The design review step, set aside

Status: not landed. For goals, the owner chose stock prompts plus a
guide that matches them: offer 7 (`land`) adds "In a goal" to `AGENTS.md`.
The `change` way is set aside for now. If it comes back, these files need
the two `must-ask` rules that stock `change` and `goal` have since gained.

These are the custom files of the review step, written and judged clean in
chat 103 (saved at `e73e3b4` on its copy branch). They were taken out of
the copy so a `land` of other work would not carry them.

To restore them, write each file below at its path. Also take these
stock files with `read_ways take`, unchanged:

- `.temper/ways/land.toml` (way `land`);
- `.temper/charters/implementer.md`, `reviewer.md` and `goal.md` (ways
  `change` and `goal`).

## `.temper/ways.toml`

````text
# .temper/ways.toml: the ways this project offers. They are the stock ways,
# except that change, goal and milestone add the design gate
# (.temper/charters/design-reviewer.md): a review of whether the documents
# still describe the code once the change lands (AGENTS.md, "Documents").
format = 1
offer = ["land", "change", "goal", "milestone"]
````

## `.temper/ways/change.toml`

````text
headline = "Change"
line = "Describe a change. One agent writes it, another reviews it, and temper lands it."
start = "change"
takes = ["words", "documents"]

[tasks.change]
executor = "change"
into = "base"
producer = "build"
gates = ["review", "design"]
landing = { ci = true, up_to_date = true }

[tasks.build]
executor = { agent = "implementer" }
contract = "change"
doing = "implementing"

[tasks.review]
executor = { agent = "reviewer" }
contract = "verdict"
doing = "in review"
max_verdicts = 1

# Whether the documents still describe the code once the change lands.
[tasks.design]
executor = { agent = "design-reviewer" }
contract = "verdict"
doing = "design review"
lens = "design currency: the documents still describe the code once this lands"
max_verdicts = 1

[reaches]
wording = "decide"
retry = "decide"
implementation = "ask"
tests = "decide"
dependency = "ask"
departure = "ask"
findings = "ask"

[[reaches.narrow]]
kind = "findings"
words = "routine repairs after landing"
class = "decide"
````

## `.temper/ways/goal.toml`

````text
headline = "Goal"
line = "Build one goal on its own branch and land it when done."
start = "goal"
takes = ["words", "documents"]

[tasks.goal]
executor = { agent = "goal" }
contract = "report"
holds = ["branch"]
lands = "whole"
into = "base"
gates = ["design"]                              # the whole branch, once, as it lands in main
landing = { ci = true, up_to_date = true }
delegates = { change = {} }

[tasks.change]
executor = "change"
into = "parent"
producer = "build"
landing = { ci = false, up_to_date = false }

[tasks.build]
executor = { agent = "implementer" }
contract = "change"
doing = "implementing"

# Whether the documents still describe the code once the goal lands.
[tasks.design]
executor = { agent = "design-reviewer" }
contract = "verdict"
doing = "design review"
lens = "design currency: the documents still describe the code once this lands"

[reaches]
wording = "decide"
retry = "decide"
implementation = "ask"
tests = "decide"
dependency = "ask"
departure = "ask"
findings = "ask"

[[reaches.narrow]]
kind = "findings"
words = "routine repairs after landing"
class = "decide"
````

## `.temper/ways/milestone.toml`

````text
headline = "Milestone"
line = "Design first. Each goal is built on its own branch and lands when done."
start = "milestone"
takes = ["words", "documents"]

[tasks.milestone]
executor = "gathering"
gathers = "goal"

[tasks.goal]
executor = { agent = "goal" }
contract = "report"
holds = ["branch"]
lands = "whole"
into = "base"
gates = ["design"]                              # the whole branch, once, as it lands in main
landing = { ci = true, up_to_date = true }
delegates = { change = {} }

[tasks.change]
executor = "change"
into = "parent"
producer = "build"
landing = { ci = false, up_to_date = false }

[tasks.build]
executor = { agent = "implementer" }
contract = "change"
doing = "implementing"

# Whether the documents still describe the code once the goal lands.
[tasks.design]
executor = { agent = "design-reviewer" }
contract = "verdict"
doing = "design review"
lens = "design currency: the documents still describe the code once this lands"

[reaches]
wording = "decide"
retry = "decide"
implementation = "ask"
tests = "decide"
dependency = "ask"
departure = "ask"
findings = "ask"

[[reaches.narrow]]
kind = "findings"
words = "routine repairs after landing"
class = "decide"
````

## `.temper/charters/design-reviewer.md`

````text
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
````

