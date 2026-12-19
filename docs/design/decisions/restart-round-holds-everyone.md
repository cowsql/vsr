# A restart is decided while every member holds, by the owner of the best history

Governs: `src/transition.c`

The round that restarts a whole group (docs/protocol-restart.md "The round") has four
choices in it:

- The survey binds nobody. Only a ballot does, and only once the survey's answers would
  allow a restart.
- The leader is the full member with the best history, not the one that noticed the outage.
- The leader decides on answers to one last question, each from the same hold as before
  that question.
- The promise is flushed, the hold is not.

Why:

- A survey that bound its receivers would stop a healthy group each time a member recovers
  slowly. Asked without a promise, at most `f` recovering members never disturb anybody.
- The owner of the best history has nothing to copy. With another leader the winning
  history, perhaps hundreds of gigabytes, would have to reach it before anybody can work,
  and the one good copy could be lost meanwhile. Only a witness's history has to be fetched,
  and only its log.
- Answers collected one after another prove nothing about one moment. Of three members seen
  recovering at different times, the first may have recovered and voted before the last one
  restarted. Voting rounds have the same problem and the same cure
  (decisions/votes-confirmed-in-rounds).
- A hold that outlived a crash or the leader would stop a group whose round was given up.
  The promise outlives both, since it is what keeps a number from being used twice and a
  member from joining an earlier number that the round has passed over.

Rejected:

- **Letting each member pick the winner from the offers it sees.** Two members can see
  different offers.
- **A fixed leader, such as the lowest ID.** It may hold the worst history or none.
- **Counting a member that installs an epoch as stuck.** It can become NORMAL from a single
  donor, so the old number wouldn't be over.
- **Ranking an unfinished installation by the view it was installing.** It may lack entries
  that were committed before that view and that another member still has.
