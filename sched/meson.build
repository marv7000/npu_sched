bpf_cc = find_program('clang')
bpftool = find_program('bpftool', dirs: ['/usr/sbin', '/sbin'])
libbpf = dependency('libbpf')
if not fs.exists('/sys/kernel/btf/vmlinux')
  error('/sys/kernel/btf/vmlinux is missing: the kernel needs BTF')
endif
if not fs.is_file('/usr/include/scx/common.bpf.h')
  error('scx/common.bpf.h not found: install scx-devel')
endif

# scx-devel 1.1.4 lacks a header its common.bpf.h includes
bpf_compat_inc = []
if not fs.is_file('/usr/include/bpf_arena_common.bpf.h') and not fs.is_file('/usr/include/scx/bpf_arena_common.bpf.h')
  bpf_compat_inc = ['-I' + meson.current_source_dir() / 'compat']
endif

vmlinux_h = custom_target(
  'vmlinux.h',
  output: 'vmlinux.h',
  command: [bpftool, 'btf', 'dump', 'file', '/sys/kernel/btf/vmlinux', 'format', 'c'],
  capture: true,
)

bpf_arch = {'x86_64': 'x86', 'aarch64': 'arm64', 'riscv64': 'riscv'}.get(host_machine.cpu_family(), host_machine.cpu_family())
scx_npu_bpf_o = custom_target(
  'scx_npu.bpf.o',
  input: 'scx_npu.bpf.c',
  output: 'scx_npu.bpf.o',
  depends: vmlinux_h,
  depfile: 'scx_npu.bpf.o.d',
  command: [
    bpf_cc,
    '-target', 'bpf',
    '-std=gnu17',
    '-g',
    '-O2',
    '-mcpu=v3',
    '-D__TARGET_ARCH_' + bpf_arch,
    '-Wall',
    '-Wno-compare-distinct-pointer-types',
    '-Wno-missing-declarations', # bpftool-generated vmlinux.h is noisy
    '-I' + meson.current_build_dir(),
    '-I' + meson.current_source_dir(), bpf_compat_inc,
    '-MD',
    '-MF', '@DEPFILE@',
    '-c', '@INPUT@',
    '-o', '@OUTPUT@',
  ],
)

scx_npu_skel = custom_target(
  'scx_npu.skel.h',
  input: scx_npu_bpf_o,
  output: 'scx_npu.skel.h',
  command: [bpftool, 'gen', 'skeleton', '@INPUT@', 'name', 'scx_npu'],
  capture: true,
)

# npu_place.py listens here. It has to be inside the repo, because the dev container only
# mounts the repo and can't see the host's /tmp.
sched_socket = meson.project_source_root() / '.npu-cache' / 'scx_npu.sock'

executable(
  'scx_npu',
  'scx_npu.c',
  scx_npu_skel,
  dependencies: libbpf,
  c_args: ['-DSCX_NPU_SOCKET="@0@"'.format(sched_socket)],
)
