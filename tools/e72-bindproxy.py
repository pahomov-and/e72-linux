#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# e72-bindproxy: ssh ProxyCommand that connects through one interface (SO_BINDTODEVICE, no root on Linux >= 5.7),
# for when another NIC on the host owns the same subnet route. Usage:
#   ssh -o "ProxyCommand=python3 -I tools/e72-bindproxy.py %h %p eno1" root@<phone>
import socket,sys,os,select
s=socket.socket(); s.setsockopt(socket.SOL_SOCKET,25,(sys.argv[3] if len(sys.argv) > 3 else "eno1").encode() + b"\0")
s.connect((sys.argv[1],int(sys.argv[2])))
while True:
    r,_,_=select.select([0,s],[],[])
    if 0 in r:
        d=os.read(0,65536)
        if not d: s.shutdown(1); continue
        s.sendall(d)
    if s in r:
        d=s.recv(65536)
        if not d: break
        os.write(1,d)
