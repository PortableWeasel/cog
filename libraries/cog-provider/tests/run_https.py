#!/usr/bin/env python3
"""Actual adapter + actual audited net against offline TLS, no paid request."""
import http.server,json,os,ssl,subprocess,sys,tempfile,threading
with tempfile.TemporaryDirectory(prefix='cog-provider-tls-') as d:
    cert,key=d+'/cert.pem',d+'/key.pem'
    subprocess.run(['openssl','req','-x509','-newkey','rsa:2048','-nodes','-keyout',key,'-out',cert,'-days','1','-subj','/CN=localhost','-addext','subjectAltName=DNS:localhost'],check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    class Handler(http.server.BaseHTTPRequestHandler):
        calls=0
        def do_POST(self):
            type(self).calls+=1
            r=json.loads(self.rfile.read(int(self.headers['Content-Length'])))
            assert self.path=='/v1/chat/completions'
            assert self.headers['Authorization']=='Bearer synthetic'
            assert r['max_tokens']==512 and r['stream'] and r['reasoning']=={'enabled':False}
            if self.calls==1:
                assert r['tools'][0]['function']['name']=='echo'
                delta={'tool_calls':[{'index':0,'id':'call_1','type':'function','function':{'name':'echo','arguments':'{"value":"WIRE_OK"}'}}]}
                finish='tool_calls'
            elif self.calls==2:
                assert self.calls==2 and len(r['messages'])==3
                assert r['messages'][1]['tool_calls'][0]['id']==r['messages'][2]['tool_call_id']=='call_1'
                assert r['messages'][2]['content']=='WIRE_OK'
                delta={'content':'WIRE_OK'};finish='stop'
            elif self.calls == 3:
                assert self.calls == 3 and r['modalities'] == ['image']
                parts = r['messages'][0]['content']
                assert parts == [
                    {'type': 'text', 'text': 'Return this image'},
                    {'type': 'image_url', 'image_url': {'url': 'data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGMQVDIGAACuAGcVHqFfAAAAAElFTkSuQmCC'}},
                ]
                delta = {'images': [parts[1]]}
                finish = 'stop'
            else:
                assert self.calls == 4 and r['modalities'] == ['text', 'audio']
                assert r['audio'] == {'format': 'pcm16', 'voice': 'alloy'}
                assert r['messages'] == [{'role': 'user', 'content': 'Speak'}]
                delta = {'audio': {'transcript': 'Hello', 'data': 'AAEC/w=='}}
                finish = 'stop'
            frame={'choices':[{'index':0,'delta':delta,'finish_reason':finish}], 'usage':{'prompt_tokens':2,'completion_tokens':3}}
            body=('data: '+json.dumps(frame)+'\r\n\r\ndata: [DONE]\r\n\r\n').encode()
            self.send_response(200);self.send_header('Content-Length',str(len(body)));self.send_header('Content-Type','text/event-stream');self.end_headers()
            for b in body:self.wfile.write(bytes([b]));self.wfile.flush()
        def log_message(self,*args):pass
    server=http.server.ThreadingHTTPServer(('127.0.0.1',0),Handler)
    tls=ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER);tls.load_cert_chain(cert,key);server.socket=tls.wrap_socket(server.socket,server_side=True)
    thread=threading.Thread(target=server.serve_forever,daemon=True);thread.start()
    try:
        env=os.environ.copy();env['COG_NET_TEST_CA']=cert;env['COG_PROVIDER_TEST_URL']=f'https://localhost:{server.server_port}/v1'
        subprocess.run([sys.argv[1]],env=env,input='synthetic\n',text=True,check=True,timeout=30)
        assert Handler.calls==4
    finally:server.shutdown();server.server_close();thread.join()
