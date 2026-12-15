# Rewrites (if c1 e1 (if c2 e2 e3)) as (if c1 e1 c2 e2 e3) and (and (and a b) c) as (and a b c) in place, keeping the layout:
# each rewrite deletes an inner head and its close paren.  Both spellings load to the same tree, so `pure merkle` of every
# definition is unchanged (how the repository was migrated; evals/parens/README.md).  Usage: python3 tools/flatten.py FILE...
import sys
def parse(s):
    st=[]; tops=[]; i=0; n=len(s)
    while i<n:
        c=s[i]
        if c==';':
            while i<n and s[i]!='\n': i+=1
            continue
        if c=='"':
            i+=1
            while i<n and s[i]!='"':
                if s[i]=='\\': i+=1
                i+=1
            st and st[-1]['kids'].append({'atom':'"','a':i,'b':i}); i+=1; continue
        if c=='(':
            st.append({'a':i,'kids':[]}); i+=1; continue
        if c==')':
            nd=st.pop(); nd['b']=i
            (st[-1]['kids'] if st else tops).append(nd); i+=1; continue
        if c.isspace(): i+=1; continue
        j=i
        while j<n and not s[j].isspace() and s[j] not in '();"': j+=1
        if st: st[-1]['kids'].append({'atom':s[i:j],'a':i,'b':j-1})
        i=j
    return tops
def head(nd): k=nd.get('kids'); return k[0].get('atom') if k and 'atom' in k[0] else None
def walk(nd, dels, chain=None):
    if 'kids' not in nd: return
    h=head(nd); ks=nd['kids']
    if h=='if' and len(ks)>=4 and 'kids' in ks[-1] and head(ks[-1])=='if':
        dels.append(ks[-1]); ks[-1]['root']=chain or nd   # the chain's first if: its arms line up under it
    if h in ('and','or') and len(ks)>=3 and 'kids' in ks[1] and head(ks[1])==h: dels.append(ks[1])   # (and (and a b) c): left-nested only, the same tree
    for k in ks: walk(k, dels, (chain or nd) if (k is ks[-1] and h=='if' and 'root' in k) else None)
def col(s,i): return i-(s.rfind('\n',0,i)+1)
def starts_line(s,i): return s[s.rfind('\n',0,i)+1:i].strip()==''
def flatten(s):
    dels=[]
    for t in parse(s): walk(t, dels)
    # an arm that starts a line moves left to two columns in from its chain's first if (the staircase of nested ifs goes):
    # every line of that arm's range moves by the same amount, the innermost arm deciding
    shift={}
    for d in sorted((d for d in dels if 'root' in d), key=lambda d: d['a']):
        if not starts_line(s,d['a']): continue
        r=d['root']; base=col(s,r['a'])+2 if starts_line(s,r['a']) else None
        if base is None: continue
        k=col(s,d['a'])-base
        if k<=0: continue
        a=s.rfind('\n',0,d['a'])+1
        while a<=d['b']:
            shift[a]=k; e=s.find('\n',a); a=len(s)+1 if e<0 else e+1
    cut=[]
    for d in dels:
        a=d['a']; e=d['kids'][0]['b']+1
        while e<len(s) and s[e]==' ': e+=1
        cut.append((a,e)); cut.append((d['b'],d['b']+1))
    for a,k in shift.items():
        if s[a:a+k]==' '*k: cut.append((a,a+k))
    out=[]; p=0
    for a,b in sorted(cut): out.append(s[p:max(a,p)]); p=max(b,p)
    out.append(s[p:]); return ''.join(out)
for f in sys.argv[1:]:
    s=open(f,newline='').read(); open(f,'w',newline='').write(flatten(s))
