"""Closed-loop load test: each simulated user opens its own connection, sends every command in
commands.txt in order with a random think time in between, and records each command's response time.

    python3 tests/simulate_load.py --host 127.0.0.1 --port 8010 --users 50 --out results_50.csv

The CSV has one row per command: ThreadID,Command,ResponseTime (microseconds).
"""
import argparse
import os
import random
import socket
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def simulate_user(thread_id, args, commands, results, lock):
    try:
        with socket.create_connection((args.host, args.port), timeout=10) as sock:
            replies = sock.makefile("rb")
            # The server greets every connection. Unless that line is read first, each recv returns
            # the previous command's reply and every timing is off by one command.
            replies.readline()
            times = []
            for command in commands:
                start = time.perf_counter()
                sock.sendall(command.encode() + b"\r\n")
                response = replies.readline().decode().strip()  # exactly one reply line per command
                elapsed_us = (time.perf_counter() - start) * 1_000_000
                times.append(elapsed_us)
                print(f"Thread {thread_id}: Sent: {command}, Received: {response}, Time: {elapsed_us:.2f} us")
                time.sleep(random.uniform(args.think_min, args.think_max))  # seconds between commands
            sock.sendall(b"exit\r\n")
        with lock:
            results.extend((thread_id, command, t) for command, t in zip(commands, times))
    except Exception as e:
        print(f"Thread {thread_id}: Error occurred - {e}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--host", default="10.129.131.148")
    parser.add_argument("--port", type=int, default=8010)
    parser.add_argument("--users", type=int, default=10, help="concurrent connections")
    parser.add_argument("--commands", default=os.path.join(HERE, "commands.txt"))
    parser.add_argument("--out", default="results.csv")
    parser.add_argument("--think-min", type=float, default=0.5, help="seconds")
    parser.add_argument("--think-max", type=float, default=1.0, help="seconds")
    args = parser.parse_args()

    with open(args.commands) as f:
        commands = [line.strip() for line in f if line.strip()]

    results, lock = [], threading.Lock()
    threads = [threading.Thread(target=simulate_user, args=(i, args, commands, results, lock))
               for i in range(args.users)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()

    with open(args.out, "w") as out:
        out.write("ThreadID,Command,ResponseTime\n")
        for thread_id, command, t in sorted(results, key=lambda r: r[0]):
            out.write(f"{thread_id},{command},{t:.4f}\n")
    print(f"Simulation complete. {len(results)} results saved to {args.out}")


if __name__ == "__main__":
    main()
