import json
import os
import socket
import struct
import time

import aie.iron as iron
import numpy as np
from aie.iron import ExternalFunction, In, ObjectFifo, Out, Program, Runtime, Worker
from aie.iron.device import Tile
from aie.helpers.taplib import TensorAccessPattern

HERE = os.path.dirname(os.path.abspath(__file__))
SOCKET = os.path.join(os.path.dirname(HERE), ".npu-cache", "scx_npu.sock")
STATUS = os.path.join(os.path.dirname(SOCKET), "npu_status.json")
PROBLEM_SIZE = 2048
RESULT_SIZE = 512
ROWS, COLS = 4, 4
CHAINS = ROWS * COLS
RESULT_MAGIC = 0x504C5253
HDR = struct.Struct(
    "<IIiiII2I"
)  # magic chain cost_initial cost_best accepted iters reserved[2]


@iron.jit
def place_design(problem: In, results: Out):
    prob_ty = np.ndarray[(PROBLEM_SIZE,), np.dtype[np.uint8]]
    res_ty = np.ndarray[(RESULT_SIZE,), np.dtype[np.uint8]]
    col_res_ty = np.ndarray[(RESULT_SIZE * ROWS,), np.dtype[np.uint8]]
    all_res_ty = np.ndarray[(RESULT_SIZE * CHAINS,), np.dtype[np.uint8]]

    solve = ExternalFunction(
        "pl_solve",
        source_file=os.path.join(HERE, "place.c"),
        arg_types=[prob_ty, res_ty, np.int32],
        include_dirs=[HERE],
    )

    prob_l3l2, prob_l2l1, res_l2l3, res_l1l2 = [], [], [], [[] for _ in range(ROWS)]
    for col in range(COLS):
        f = ObjectFifo(prob_ty, name=f"prob_L3L2_{col}", depth=1)
        prob_l3l2.append(f)
        prob_l2l1.append(
            f.cons().forward(obj_type=prob_ty, name=f"prob_L2L1_{col}", depth=1)
        )
        out = ObjectFifo(col_res_ty, name=f"res_L2L3_{col}", depth=1)
        res_l2l3.append(out)
        parts = out.prod().join(
            [RESULT_SIZE * row for row in range(ROWS)],
            obj_types=[res_ty] * ROWS,
            names=[f"res_L1L2_{col}_{row}" for row in range(ROWS)],
            depths=[1] * ROWS,
        )
        for row in range(ROWS):
            res_l1l2[row].append(parts[row])

    def core_fn(prob_in, res_out, solve, chain):
        r = res_out.acquire(1)
        p = prob_in.acquire(1)
        solve(p, r, chain)
        prob_in.release(1)
        res_out.release(1)

    workers = [
        Worker(
            core_fn,
            [prob_l2l1[col].cons(), res_l1l2[row][col].prod(), solve, col * ROWS + row],
            stack_size=0x800,
            tile=Tile(col, 2 + row),
        )  # compute rows start at 2
        for row in range(ROWS)
        for col in range(COLS)
    ]

    res_taps = TensorAccessPattern.full((RESULT_SIZE * CHAINS,)).partition(COLS)

    def sequence(prob, res, prob_hs, res_hs):
        for col in range(COLS):
            prob_hs[col].fill(prob)
        for col in range(COLS):
            res_hs[col].drain(res, res_taps[col], wait=True)

    rt = Runtime(
        sequence,
        [
            prob_ty,
            all_res_ty,
            [f.prod() for f in prob_l3l2],
            [f.cons() for f in res_l2l3],
        ],
    )
    return Program(iron.get_current_device(), rt, workers=workers).resolve_program()


def solve(problem: bytes):
    prob_t = iron.tensor(np.frombuffer(problem, dtype=np.uint8).copy(), device="npu")
    res_t = iron.zeros(RESULT_SIZE * CHAINS, dtype=np.uint8, device="npu")
    place_design(prob_t, res_t)
    raw = res_t.numpy().tobytes()
    blobs = [raw[i * RESULT_SIZE : (i + 1) * RESULT_SIZE] for i in range(CHAINS)]
    best = None
    for i, blob in enumerate(blobs):
        magic, _, _, cost_best = HDR.unpack_from(blob)[:4]
        if magic == RESULT_MAGIC and (
            best is None or cost_best < HDR.unpack_from(blobs[best])[3]
        ):
            best = i
    return blobs, best


def write_status(solves, busy_s):
    status = {"time": time.time(), "solves": solves, "busy_s": busy_s}
    with open(STATUS + ".tmp", "w") as f:
        json.dump(status, f)
    os.replace(STATUS + ".tmp", STATUS)


def recv_exact(conn, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = conn.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return bytes(buf)


def main():
    os.makedirs(os.path.dirname(SOCKET), exist_ok=True)
    if os.path.exists(SOCKET):
        os.unlink(SOCKET)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(SOCKET)
    os.chmod(SOCKET, 0o666)
    srv.listen(1)
    solve(bytes(PROBLEM_SIZE))
    solves = 0
    busy_s = 0.0
    while True:
        conn, _ = srv.accept()
        with conn:
            while (prob := recv_exact(conn, PROBLEM_SIZE)) is not None:
                t0 = time.perf_counter()
                blobs, best = solve(prob)
                busy_s += time.perf_counter() - t0
                if best is None:
                    conn.sendall(bytes(RESULT_SIZE))  # magic 0 = no answer
                    continue
                conn.sendall(blobs[best])
                solves += 1
                write_status(solves, busy_s)


if __name__ == "__main__":
    main()
