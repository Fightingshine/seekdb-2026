#!/usr/bin/env python3
"""Independent HTTP fault fixture for native AI column integration tests.

Routes select behavior. Production code has no knowledge of these routes.
"""
import argparse
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import socket
import threading
import time


def serve(port, output):
    output=Path(output);output.parent.mkdir(parents=True,exist_ok=True)
    lock=threading.Lock();attempts=Counter();active=0;peak=0
    class Handler(BaseHTTPRequestHandler):
        def log_message(self,*args):pass
        def do_GET(self):
            nonlocal peak
            with lock:
                status=409 if active else 200
                if status==200:
                    attempts.clear();peak=0;output.write_text('')
            self.send_response(status);self.send_header('Content-Length','0');self.end_headers()
        def do_POST(self):
            nonlocal active,peak
            start=time.time()
            try:
                request=json.loads(self.rfile.read(int(self.headers.get('Content-Length','0'))))
            except (ValueError,UnicodeError):
                request={}
            user=next((str(m.get('content','')) for m in request.get('messages',[]) if m.get('role')=='user'),str(request.get('input','')))
            key=(self.path,user)
            with lock:
                attempts[key]+=1;attempt=attempts[key];active+=1;peak=max(peak,active)
                event={'phase':'arrived','path':self.path,'input':user,'attempt':attempt,'time':start,'active':active,'peak':peak,'request':request}
                with output.open('a') as f:f.write(json.dumps(event,ensure_ascii=False)+'\n')
            route=self.path.strip('/').split('/')[0]
            delay=1.5 if route=='slow' else (0.3 if route=='fail' else 0.03)
            time.sleep(delay)
            status=200
            if route=='fail':status=500
            if route=='429-once' and attempt==1:status=429
            if route=='bad-json':content='{unclosed'
            elif route=='bad-integer':content='7 trailing text'
            elif route=='overflow':content='9223372036854775808'
            elif route=='bad-number':content='0x10'
            elif route=='float-overflow':content='1e100'
            elif route=='tiny-overflow':content='300'
            elif route=='oversized':content='x'*1000
            elif any('valid JSON value' in str(m.get('content','')) for m in request.get('messages',[]) if m.get('role')=='system'):
                content=json.dumps({'source':user},ensure_ascii=False)
            elif any('base-10 integer' in str(m.get('content','')) for m in request.get('messages',[]) if m.get('role')=='system'):
                content='19'
            else:content='echo:'+user
            if self.path.endswith('/embeddings'):
                vector=[1.0,2.0,3.0] if route=='bad-vector' else [1.0,2.0,3.0,4.0]
                response={'data':[{'index':0,'embedding':vector}]}
            else:response={'choices':[{'message':{'role':'assistant','content':content}}]}
            if status!=200:response={'error':{'message':'injected failure'}}
            lost=route=='drop-once' and attempt==1
            if lost:
                try:self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:pass
                self.connection.close()
            else:
                payload=json.dumps(response,ensure_ascii=False).encode()
                try:
                    self.send_response(status);self.send_header('Content-Type','application/json');self.send_header('Content-Length',str(len(payload)));self.end_headers();self.wfile.write(payload)
                except (BrokenPipeError,ConnectionResetError):pass
            with lock:
                active-=1
                event={'phase':'finished','path':self.path,'input':user,'attempt':attempt,'time':time.time(),'status':status,'response_lost':lost}
                with output.open('a') as f:f.write(json.dumps(event,ensure_ascii=False)+'\n')
    ThreadingHTTPServer(('127.0.0.1',port),Handler).serve_forever()

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--port',type=int,default=19125);p.add_argument('--output',default='/tmp/s11-fault-events.jsonl');a=p.parse_args();serve(a.port,a.output)
