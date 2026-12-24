#!/usr/bin/env python3
# Uso: misura_pdf.py <maildir> <cartella-temporanea-in-RAM> <passo>. Servono cjxl e djxl. Le cartelle A-D prodotte
# contengono dati ricavati dalla posta: misurarle con hyperfs-b64probe e poi cancellarle.
import os,sys,re,zlib,hashlib,random,email,subprocess,collections
from email import policy
from multiprocessing import Pool
MAIL,OUT,STEP=sys.argv[1],sys.argv[2],int(sys.argv[3])
START=re.compile(rb'stream\r?\n')

def pdfs(path):
    try: m=email.message_from_bytes(open(path,'rb').read(),policy=policy.compat32)
    except Exception: return []
    out=[]
    for p in m.walk():
        if p.is_multipart(): continue
        try: d=p.get_payload(decode=True)
        except Exception: continue
        if d and d[:5]==b'%PDF-': out.append(d)
    return out

def redo(raw,data):
    wb=(raw[0]>>4)+8
    for lv in (6,9,1,5,4,7,8,3,2,0):
        for ml in (8,9):
            c=zlib.compressobj(lv,zlib.DEFLATED,wb,ml)
            first=c.compress(data[:65536])
            if not raw.startswith(first): continue
            if first+c.compress(data[65536:])+c.flush()==raw: return True
    return False

def split(d):
    st=collections.Counter(); cuts=[]; pos=0
    h=hashlib.sha256(d).hexdigest()
    while True:
        m=START.search(d,pos)
        if not m: break
        a=m.end(); e=d.find(b'endstream',a)
        if e<0: break
        head=d[max(0,d.rfind(b'obj',max(0,m.start()-4096),m.start())):m.start()]
        body=d[a:e]; pos=e+9; n=len(body)
        if b'DCTDecode' in head and b'FlateDecode' not in head and body[:3]==b'\xff\xd8\xff':
            end=body.rfind(b'\xff\xd9')+2
            if end>2: cuts.append(('jpeg',a,a+end,None,False)); st['jpeg']+=end; st['n_jpeg']+=1; continue
        if b'FlateDecode' in head and n>8:
            o=zlib.decompressobj()
            try: data=o.decompress(body,256<<20)
            except zlib.error: data=None
            if data is not None and o.eof:
                used=n-len(o.unused_data); ok=redo(body[:used],data)
                st['flate']+=used; st['n_flate']+=1; st['inflated']+=len(data)
                if ok: st['flate_ok']+=used; st['n_flate_ok']+=1
                cuts.append(('flate',a,a+used,data,ok)); continue
            st['flate_bad']+=n; continue
        st['jbig_jpx_ccitt' if re.search(rb'CCITTFax|JBIG2|JPXDecode',head) else 'altri_stream']+=n
    st['totale']+=len(d); st['struttura']+=len(d)-sum(st[k] for k in ('jpeg','flate','flate_bad','jbig_jpx_ccitt','altri_stream'))
    st['cifrati']+=1 if b'/Encrypt' in d else 0
    # tre forme: A = originale, B = scomposto (solo cio' che torna identico), C = limite (tutto il Flate)
    def put(kind,name,buf):
        p=f'{OUT}/{kind}/{name}'
        if not os.path.exists(p):
            t=p+f'.{os.getpid()}'; open(t,'wb').write(buf); os.replace(t,p)
    put('A',h,d)
    jx={}
    for i,(k,a,b,_,_) in enumerate(cuts):
        if k!='jpeg': continue
        j=d[a:b]; jh=hashlib.sha256(j).hexdigest(); t=f'{OUT}/t/{jh}.{os.getpid()}'
        open(t+'.jpg','wb').write(j)
        ok=subprocess.run(['cjxl',t+'.jpg',t+'.jxl','--lossless_jpeg=1','-e','7','--num_threads=0'],capture_output=True).returncode==0 \
           and subprocess.run(['djxl',t+'.jxl',t+'.out.jpg','--num_threads=0'],capture_output=True).returncode==0 \
           and open(t+'.out.jpg','rb').read()==j
        if ok:
            x=open(t+'.jxl','rb').read()
            if len(x)<len(j): jx[i]=(jh,x); st['jpeg_ok']+=len(j); st['jxl']+=len(x)
        for s in ('.jpg','.jxl','.out.jpg'):
            if os.path.exists(t+s): os.remove(t+s)
    for kind,all_flate in (('B',False),('C',True),('D',None)):
        sk=bytearray(); last=0
        for i,(k,a,b,data,ok) in enumerate(cuts):
            if k=='flate' and all_flate is not None and (ok or all_flate): name,buf=hashlib.sha256(data).hexdigest(),data
            elif k=='jpeg' and i in jx: name,buf=jx[i]
            else: continue
            put(kind,name,buf); sk+=d[last:a]+b'\0'*16; last=b
        sk+=d[last:]
        put(kind,'s'+h,bytes(sk))
    return st

files=sorted(os.path.join(r,f) for r,_,fs in os.walk(MAIL) for f in fs if not f.startswith('dovecot'))
random.Random(7).shuffle(files); files=files[::STEP]
for k in ('A','B','C','D','t'): os.makedirs(f'{OUT}/{k}',exist_ok=True)
with Pool(16) as pool:
    seen=set(); uniq=[]; na=0; tb=0
    for lst in pool.imap(pdfs,files,8):
        for d in lst:
            na+=1; tb+=len(d); h=hashlib.sha256(d).digest()
            if h not in seen: seen.add(h); uniq.append(d)
    print(f'messaggi {len(files)}; PDF {na} ({tb} byte); distinti {len(uniq)} ({sum(map(len,uniq))} byte)',flush=True)
    tot=collections.Counter()
    for st in pool.imap_unordered(split,uniq,1): tot+=st
for k,v in sorted(tot.items()): print(f'{k:16} {v}')
