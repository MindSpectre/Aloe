"""Independent checks of the captured soak, safe to use while the supervisor is running."""
import csv
from collections import Counter
from datetime import datetime
from pathlib import Path
import json
import sys

path = Path(sys.argv[1])
duration = int(sys.argv[2])
manifest = json.loads((path/'status.json').read_text())
assert manifest['revision'] == Path('REVISION').read_text().strip() == 'ec056456801fa43a67221cfdca9429eddb6e2a7e'
assert manifest['target_seconds'] == duration
assert manifest['interval'] == (15 if duration == 28800 else 10)
finished = manifest['result'] != 'RUNNING'
print(manifest['result'],manifest['updated'],'elapsed',manifest['elapsed'],'end',manifest['target_end'])
assert not manifest['errors'], manifest['errors']
if not finished:
    age = (datetime.now().astimezone() - datetime.fromisoformat(manifest['updated'])).total_seconds()
    assert age < 100, f'stale status: {age}s'

def records(name):
    with (path/(name+'.csv')).open() as f:
        return list(csv.DictReader(f))

# The batch size cycles every four batches and the message sizes every nine.
sizes = [1,64,1447,1448,1449,8192,16384,65539,131071]
prefix = [(0,0)]
for i in range(36):
    count = [1,8,16,32][i%4]
    n,sz = prefix[-1]
    prefix.append((n+count,sz+sum(sizes[(i+j)%9] for j in range(count))))

for name in ['direct','churn','asan','runtime']:
    worker = manifest['workers'][name]
    assert (path/(name+'.err')).stat().st_size == 0, name+' stderr'
    rows = records(name)
    prev = 0
    elapsed = 0
    for i,row in enumerate(rows):
        t = float(row['elapsed'])
        assert t>elapsed and t-elapsed<90, (name,i,t,elapsed)
        elapsed=t
        n=int(row['exchanges'])
        assert n>prev,(name,i,n,prev)
        prev=n
        if name in ('churn','asan'):
            b=int(row['next_batch'])
            q,r=divmod(b,36)
            expected=tuple(c*q+d for c,d in zip(prefix[-1],prefix[r]))
            assert (n,int(row['echo_bytes']))==expected,(name,b,n,expected)
            assert int(row['drains'])==b and int(row['opened'])==n==int(row['closed'])
            assert all(int(row[k])==0 for k in ['loans','slots','pending_timers'])
        else:
            assert int(row['echo_bytes'])==64*n
            if name=='direct':
                assert int(row['callbacks'])==2*n
        if row['final']=='1':
            assert i==len(rows)-1 and t>=duration and row['opened']==row['closed']
            if name=='runtime':
                assert row['accepted']==row['server_closed']==row['opened']
                assert sum(int(row[k]) for k in ['shard0_bytes','shard1_bytes'])==64*n
            else:
                assert all(int(row[k])==0 for k in ['loans','slots','pending_timers'])
    if finished:
        assert rows[-1]['final']=='1' and worker['status']=='passed' and worker['rc']==0
    elif manifest['elapsed']>90:
        assert elapsed + 90 > manifest['elapsed']
    batches = f", {rows[-1]['next_batch']} batches" if rows and name in ('churn', 'asan') else ''
    print(f'{name} {len(rows)} samples {elapsed} s {prev} exchanges{batches}')
checks=records('checks')
assert all(r['rc']=='0' and r['passed']=='1' and int(r['cases'])>0 for r in checks)
counts=Counter((int(r['round']),r['suite']) for r in checks)
assert all(n==1 for n in counts.values())
print(len(checks),'checks',sum(int(r['cases']) for r in checks if r['suite']!='direct-asan'),'test cases')
if finished:
    assert manifest['result']=='PASSED' and manifest['elapsed']>=duration
    assert len(manifest['suites'])==7
    assert set(counts)=={(i+1,tag) for i in range(duration//120) for tag in manifest['suites']}
    assert 'PASSED' in Path(str(path)+'.service.txt').read_text()
    print('Independent audit passed')
