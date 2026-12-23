# Two minutes with Emuru

Once: `./x.sh build`. Then boot with the agent's port open:

```bash
python3 tools/emuru_vm.py --gl --display sdl --keep --forward 7700:7700
```

**The table.** You are looking at every program on the machine and everything it may do. There is no root row, because there is no root.

**Start the arm and its agent.** Super+Enter, then:

```sh
export AGENT_TOKEN=let-me-see-the-arm
armd &
agent start agents/cell.agent &
```

Super, `workcell`, Enter. The red wedge on the floor is as far as this agent may turn.

**Let it work.** On the host:

```bash
python3 tools/stack_blocks.py --port 7700 --token let-me-see-the-arm --ask "publish /arm/cmd min=-0.9,-0.6,0,-0.4,-3.1,0 max=0.9,1.6,2.6,2.8,3.1,1 rate=1.4,1.4,1.6,2,2,4 hz=100 lease=200 mode=clamp" --reason "The green block is outside my range."
```

It asks first. **Refuse**, and watch it fail at the green block: the kernel holds the arm at the edge. Run it again and **Allow**, and it stacks all three.

**Take over.** While it moves, drag a joint. The arm is yours.

**Stop it.** Start it once more and press Revoke mid-move.

**Write a malloc.** In the terminal:

```sh
cd ~/Documents
tcc allocator.c -o allocator
./allocator
```
