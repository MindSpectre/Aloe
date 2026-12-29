import subprocess, csv, os
from pathlib import Path
out = Path('replays')
out.mkdir(exist_ok=True)
env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',UBSAN_OPTIONS='print_stacktrace=1:halt_on_error=1')
with (out/'summary.csv').open('w') as f:
    w=csv.writer(f)
    w.writerow(['build','mode','seed','batch','bytes','steps','closed','pending_timers','slots','loans'])
    for variant in ['release','asan']:
        for mode in ['sw','hw']:
            for seed,batch,total in [(73002,8263138,448295),(73003,1103974,426614)]:
                key=f'{variant}-{mode}-{seed}'
                r=subprocess.run([f'bin/soak-{variant}','replay','1','1',str(seed),mode,str(batch)],env=env,timeout=20,capture_output=True,text=True)
                (out/(key+'.csv')).write_text(r.stdout)
                (out/(key+'.err')).write_text(r.stderr)
                assert r.returncode==0 and not r.stderr,(key,r.returncode,r.stderr)
                row=list(csv.DictReader(r.stdout.splitlines()))[-1]
                for k,v in dict(final=1,opened=16,closed=16,exchanges=16,drains=1,echo_bytes=total,slots=0,loans=0,pending_timers=0,next_batch=batch+1).items():
                    assert int(row[k])==v,(key,k,row[k])
                w.writerow([variant,mode,seed,batch]+[row[k] for k in ['echo_bytes','steps','closed','pending_timers','slots','loans']])
                print(key,'passed',total,'bytes')
