#!/usr/bin/env python3
"""Minimal fake of Hyprland IPC: usage: fake_hyprland.py <clients.json> <socket dir>"""
import socket, json, os, sys, threading, time
d=sys.argv[2]
mons=[{"id":0,"name":"eDP-1","x":0,"y":0,"width":1920,"height":1080,"scale":1.0,"transform":0,"activeWorkspace":{"id":1},"specialWorkspace":{"id":0},"dpmsStatus":True},
      {"id":1,"name":"HDMI-A-1","x":1920,"y":0,"width":2560,"height":1440,"scale":1.0,"transform":0,"activeWorkspace":{"id":2},"specialWorkspace":{"id":0},"dpmsStatus":False}]
def cl(x,y,w,h,ws,mon=0,fs=0,fl=False,mapped=True):
    return {"mapped":mapped,"hidden":False,"at":[x,y],"size":[w,h],"workspace":{"id":ws},"monitor":mon,"floating":fl,"fullscreen":fs,"pinned":False}
scen=json.load(open(sys.argv[1]))
def serve(path,fn):
    if os.path.exists(path): os.unlink(path)
    s=socket.socket(socket.AF_UNIX); s.bind(path); s.listen(5)
    while True:
        c,_=s.accept(); fn(c)
def one(c):
    req=c.recv(256).decode()
    c.sendall(json.dumps(mons if "monitors" in req else scen).encode()); c.close()
def two(c): time.sleep(3600)
threading.Thread(target=serve,args=(d+"/.socket.sock",one),daemon=True).start()
threading.Thread(target=serve,args=(d+"/.socket2.sock",two),daemon=True).start()
time.sleep(3600)
