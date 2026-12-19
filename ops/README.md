# ops

Infrastructure for the scheduled runs, not part of the project. The agent never changes this folder.

`run-lock.sh` makes sure only one run works at a time. Each run takes the lock first, renews it after every push, and releases it last. Runs have no time limit; a lock that hasn't been renewed for 2 hours belongs to a run that stopped, and the next run takes it over. A run whose lock was taken over learns it at its next renewal and stops. See the comments in the script. The lock lives on the branch `claude/run-lock`.
