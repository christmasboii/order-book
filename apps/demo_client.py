"""Tiny scripted client for the order gateway: two traders, one crossing trade.

Run the server first (./build/lob_server 9000), then: python apps/demo_client.py
"""
import socket
import sys
import time

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 9000


def connect():
    s = socket.create_connection(("127.0.0.1", PORT))
    s.settimeout(1.0)
    return s


def send(s, line):
    print(f"> {line}")
    s.sendall((line + "\n").encode())


def drain(name, s):
    time.sleep(0.1)
    try:
        for line in s.recv(65536).decode().splitlines():
            print(f"  [{name}] {line}")
    except socket.timeout:
        pass


alice, bob = connect(), connect()
send(alice, "LIMIT S 1 10050 100")
send(alice, "LIMIT S 2 10060 50")
drain("alice", alice)
send(bob, "LIMIT B 1 10060 120")  # sweeps 100 @ 10050 and 20 @ 10060
drain("bob", bob)
drain("alice", alice)
send(alice, "CANCEL 2")
send(bob, "LIMIT B 2 1 5 FOK")  # nothing to fill against -> rejected
drain("alice", alice)
drain("bob", bob)
