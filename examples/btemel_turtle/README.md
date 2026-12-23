# turtlesim with a behavior tree

`tree.xml` drives turtlesim to one goal after another with [btemel](https://github.com/Nyanziba/btemel).
Two goals are too near to a wall: the guard halts `DriveTo`, which stops the turtle, and the tree
backs off. Before anything moves, the program checks that no key is read too early and that
`DriveTo` never moves while a wall is near.

```sh
git clone https://github.com/Nyanziba/btemel ../../../btemel   # beside this repository
./demo.sh                                                      # then open http://localhost:8080
```

`demo.sh` needs Emela 0.29.2 (`EMELA=<path>` if it is not in `~/.emela/bin`) and Node.js for the
viewer. The viewer may pause the tree and change values, as turtlesim is a simulation. In a pause the
turtle still follows its last command for up to a second, and no guard looks at the wall. On a robot, use `Live.run` in place of
`Live.operate`.

A guard must not wait for a message, because every tick waits for the guards. So the program takes
the first pose before the tree runs, and a second task writes each later one to the blackboard.
