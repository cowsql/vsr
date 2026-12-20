# Papers

The published work that vsr builds on, and how vsr relates to each paper. Read the
2012 paper first: vsr follows it. The PDFs aren't kept here, since this repository is
public and most of the papers may not be republished.

To read one, download it from its `PDF` link (`curl -sSL -o paper.pdf URL`) and turn it
into text with `pdftotext -layout paper.pdf`. The SHA-256 is that of the copy that this
list describes. A file with another sum may be another revision.

## The protocol

**Viewstamped Replication Revisited.** Barbara Liskov and James Cowling, 2012.

- PDF: <https://pages.cs.wisc.edu/~remzi/Classes/739/Papers/vr-revisited.pdf>
- SHA-256: `1b16284a0a443d08992bd0fd0f032587e34e3e81f61f1871d39a4e4a6e22cfa6`
- Official page: <https://hdl.handle.net/1721.1/71763>, technical report
  MIT-CSAIL-TR-2012-021, dated 23 July 2012. It needs a browser. The PDF above was
  built a month earlier, on 24 June 2012.

This is the whole protocol: normal operation, view changes, recovery, checkpoints and
state transfer, reconfiguration. It replaces the description of 1988. What vsr adds to
it, and why, is in [design/model.md](design/model.md) "Deliberate additions to the
paper".

## A correction to its recovery

**Recovering Shared Objects Without Stable Storage.** Ellis Michael, Dan R. K. Ports,
Naveen Kr. Sharma and Adriana Szekeres, DISC 2017.

- PDF: <https://drops.dagstuhl.de/storage/00lipics/lipics-vol091-disc2017/LIPIcs.DISC.2017.36/LIPIcs.DISC.2017.36.pdf>
- SHA-256: `3177cab5cbb54b2aea0de7e1a18b8c6d8fa64600122b48ebba4a72cb2c08cde0`
- Official page: <https://doi.org/10.4230/LIPIcs.DISC.2017.36>

It asks how replicas can stay correct when a crash makes them forget everything.
Section 6 shows that the recovery of the 2012 paper isn't safe then: a replica can vote
for a view, lose its state, and recover into a lower view, and a committed operation can
be lost once its old vote counts. It isn't a new version of the protocol.

vsr closes the same hole in another way. The paper has each replica keep and send a
*crash vector*, a count of restarts for each member, by which old votes are recognised.
In vsr a new primary asks the voters to confirm their votes in a round of its own, and
nothing is stored. See "Votes confirmed in rounds" in the same section of
[design/model.md](design/model.md). The decision that it cites says why the crash vector
was rejected.

## Background

vsr follows none of these where they differ from the 2012 paper.

| Paper | What it is for | Where |
| --- | --- | --- |
| Brian M. Oki and Barbara H. Liskov, *Viewstamped Replication: A New Primary Copy Method to Support Highly-Available Distributed Systems*, PODC 1988 | the original protocol, described as part of a transaction system | [PDF](https://www.cs.princeton.edu/courses/archive/fall11/cos518/papers/viewstamped.pdf), <https://doi.org/10.1145/62546.62549> |
| Brian M. Oki, *Viewstamped Replication for Highly Available Distributed Systems*, MIT-LCS-TR-423, 1988 | the same work at full length | <https://hdl.handle.net/1721.1/149675> (needs a browser) |
| Barbara Liskov, *From Viewstamped Replication to Byzantine Fault Tolerance*, 2010 | how the protocol came about, and what became of it | <https://doi.org/10.1007/978-3-642-11294-2_7> |
| Robbert van Renesse, Nicolas Schiper and Fred B. Schneider, *Vive la Différence: Paxos vs. Viewstamped Replication vs. Zab*, 2014 | how the three protocols relate | [PDF](https://arxiv.org/pdf/1309.5671v3) |
