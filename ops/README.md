# ops

Infrastructure for the scheduled runs, not part of the project. The agent never changes this folder.

`run-lock.sh` makes sure only one scheduled run works at a time. Each run takes the lock first and releases it last; see the comments in the script. The lock lives on the branch `claude/run-lock`.
