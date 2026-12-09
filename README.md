# npu_sched

Many recent devices, like my AMD ThinkPad P14s, come with a new device called a "Neural Processing Unit", or as I like to call them: "No Purpose Units".

The AMD Phoenix XDNA NPU is supposed to accelerate AI-related tasks, but it's basically never used for anything else. I'd hate for that precious silicon to go to waste, so let's make it do something it was probably never intended to do:

Scheduling tasks!

![npu_top preview](preview.png)

## How it works

- `sched/scx_npu.bpf.c`: Basic BPF scheduler, running on its own. Follows the NPU's advice where it can.
- `sched/scx_npu.c`: The root daemon: it looks at the busiest tasks every 50 ms and asks the NPU where they should run.
- `sched/npu_place.py`: The solver host script in the dev container. It feeds the problem to the NPU and sends the answer back to the daemon.
- `sched/place.c`: The kernel that runs on the NPU tiles. It does simulated annealing to pick a CPU for each task.

The daemon and the solver talk over a unix socket. If the NPU doesn't answer, the scheduler just runs without advice.

## Testing

Setup (once):
```sh
sudo zypper in bpftool libbpf-devel scx-devel                      # openSUSE Tumbleweed
docker build -f docker/Dockerfile      -t npu-dev:xrt  docker      # XRT + XDNA plugin (takes some time)
docker build -f docker/Dockerfile.iron -t npu-dev:iron docker      # mlir-aie v1.4.5 + Peano
./npu xrt-smi validate                                             # NPU sanity check
```

Build and run:
```sh
meson setup build && ninja -C build

# In two different terminals, run:
./npu python3 sched/npu_place.py
# and
sudo build/sched/scx_npu

# Optionally, to see NPU load and solve stats:
python3 sched/npu_top.py
```

Ctrl-C, the daemon exiting, the sched_ext watchdog or SysRq-S all switch back to the default scheduler. `cat /sys/kernel/sched_ext/state` shows whether it's active.
