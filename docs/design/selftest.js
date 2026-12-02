// The page's self-test: open index.html?selftest. It checks the engine's pure functions on a fixture trace, writes
// "PASS n" or one "FAIL <case>: <detail>" line per failure into #selftest-result, and leaves the fixture selected so
// the page renders it. scripts/check-design-traces.py --browser reads the result through headless Chrome.
(function () {
    'use strict';

    const sample = {
        id: 'sample',
        title: 'Self-test sample',
        summary: 'A fixture for the self-test: five steps over four lanes.',
        script: 'tests/scenarios/tcp/handshake/passive-open.pkt',
        test: null,
        descriptor: 4,
        bound: [6, 7],
        lanes: ['peer', 'queue', 'stack', 'transmitter'],
        initial: {connection: {state: 'Closed'}},
        steps: [
            {
                lane: 'queue', from: 'peer', call: 'ShardQueue::receive', at: 'common/loop/queue/shard_queue.hpp',
                text: 'The SYN arrives in a burst.', wire: {dir: 'in', segment: 'S 0:0(0) win 65535 <mss 1460>'},
                set: {packets: {P1: 'SYN · the burst'}}, line: 5,
            },
            {
                lane: 'stack', from: 'queue', call: 'Stack::process', at: 'common/tcp/stack/tcp_stack.hpp',
                text: 'The stack takes the segment.',
                set: {connection: {state: 'SynReceived', 'snd.una': 0}, packets: {P1: 'SYN · Receiver'}},
            },
            {
                lane: 'transmitter', from: 'stack', call: 'Transmitter::send_control',
                at: 'common/tcp/stack/detail/transmitter.hpp', text: 'The SYN-ACK is kept in the queue and lent.',
                set: {
                    retransmission: {queue: [{range: '0:1', packet: 'P2', lent: true, reported: false, lost: false}]},
                    packets: {P1: null, P2: 'SYN-ACK · queue #0 · lent'}, timers: {timer: 'Retransmit, +1 s'},
                },
                line: 6,
            },
            {
                lane: 'queue', from: 'transmitter', call: 'ShardQueue::flush', at: 'common/loop/queue/shard_queue.hpp',
                text: 'The ring goes to the device.', wire: {dir: 'out', segment: 'S. 0:0(0) ack 1 win 65535 <mss 1460>'},
                set: {
                    shard: {tx_ring: 0},
                    retransmission: {queue: [{range: '0:1', packet: 'P2', lent: true, reported: false, lost: false}]},
                },
            },
            {
                lane: 'stack', from: 'peer', call: 'Stack::process', at: 'common/tcp/stack/tcp_stack.hpp',
                text: 'The ACK frees the entry.', wire: {dir: 'in', segment: '. 1:1(0) ack 1 win 65535'},
                set: {
                    connection: {state: 'Established', 'snd.una': 1}, retransmission: {queue: []},
                    packets: {P2: null}, timers: {timer: null},
                },
                line: 7,
            },
        ],
    };

    function equal(a, b) {
        return JSON.stringify(a) === JSON.stringify(b);
    }

    function run() {
        const Aloe = window.Aloe;
        const failures = [];
        let count = 0;
        function check(name, body) {
            count += 1;
            try {
                const problem = body();
                if (problem) {
                    failures.push(`FAIL ${name}: ${problem}`);
                }
            } catch (error) {
                failures.push(`FAIL ${name}: threw ${error && error.message}`);
            }
        }

        Aloe.trace(sample);
        const registered = Aloe.traces().find((trace) => trace.id === 'sample');

        check('stateAt applies patches in order and null deletes', () => {
            const second = Aloe.stateAt(registered, 1);
            if (second.packets.P1 !== 'SYN · Receiver') {
                return `P1 after step 2 is ${second.packets.P1}`;
            }
            const third = Aloe.stateAt(registered, 2);
            if ('P1' in third.packets) {
                return 'P1 survives its null at step 3';
            }
            if (Aloe.stateAt(registered, -1).connection.state !== 'Closed') {
                return 'index -1 is not the initial state';
            }
            return null;
        });

        check('changedAt marks only changed keys', () => {
            const fourth = Aloe.changedAt(registered, 3);
            if (!fourth.has('shard.tx_ring')) {
                return 'shard.tx_ring is not marked at step 4';
            }
            if (fourth.has('retransmission.queue')) {
                return 'an equal queue set again is marked';
            }
            const first = Aloe.changedAt(registered, 0);
            if (!first.has('packets.P1') || first.has('connection.state')) {
                return `step 1 marks ${[...first].join(', ')}`;
            }
            return null;
        });

        check('removedAt lists deleted keys and keeps dotted ones', () => {
            const gone = Aloe.removedAt(registered, 4);
            if (gone.includes('connection.snd.una')) {
                return 'snd.una, set again at step 5, is listed as gone';
            }
            if (!gone.includes('packets.P2') || !gone.includes('timers.timer')) {
                return `step 5 lists ${gone.join(', ')}`;
            }
            return null;
        });

        check('checkedAt ticks connection keys only inside the bound', () => {
            const cases = [
                [2, 'snd.una', true, 'a connection key at line 6, inside the bound'],
                [0, 'snd.una', false, 'a connection key at line 5, before the descriptor is bound'],
                [0, 'nodes_available', true, 'a stack key at line 5'],
                [1, 'snd.una', false, 'a step with no line'],
                [2, 'flags', false, 'a key no run records'],
            ];
            for (const [index, key, expected, what] of cases) {
                if (Aloe.checkedAt(registered, index, key) !== expected) {
                    return `${what}: ${!expected}`;
                }
            }
            return null;
        });

        check('parseHash clamps', () => {
            const other = {id: 'other', steps: [{}, {}]};
            const traces = [registered, other];
            const cases = [
                ['#sample/3', 'sample', 2],
                ['#sample/99', 'sample', 4],
                ['#nope/2', 'sample', 0],
                ['', 'sample', 0],
                ['#other/0', 'other', 0],
            ];
            for (const [hash, id, step] of cases) {
                const parsed = Aloe.parseHash(hash, traces);
                if (parsed.trace !== id || parsed.step !== step) {
                    return `${JSON.stringify(hash)} gives ${parsed.trace}/${parsed.step}`;
                }
            }
            return null;
        });

        check('reduce keeps the layering', () => {
            const line = Aloe.reduce([{from: 'a', to: 'b'}, {from: 'b', to: 'c'}, {from: 'a', to: 'c'}]);
            if (!equal(line.map((e) => `${e.from}>${e.to}`).sort(), ['a>b', 'b>c'])) {
                return `the line keeps ${line.map((e) => `${e.from}>${e.to}`).join(' ')}`;
            }
            const diamond = [{from: 'a', to: 'b'}, {from: 'a', to: 'c'}, {from: 'b', to: 'd'}, {from: 'c', to: 'd'}];
            if (Aloe.reduce(diamond).length !== 4) {
                return 'the diamond lost an edge';
            }
            return null;
        });

        check('validate names what is wrong', () => {
            const bad = {
                id: 'bad', title: 'Bad', lanes: ['peer', 'queue'], initial: {},
                steps: [
                    {lane: 'stack', call: 'A::a', at: 'x', text: 't'},
                    {lane: 'queue', from: 'app', call: 'A::a', at: 'x', text: 't'},
                    {lane: 'queue', call: 'A::a', at: 'x', text: 't', set: {bogus: {a: 1}}},
                    {lane: 'queue', at: 'x', text: 't'},
                ],
            };
            const messages = Aloe.validate(bad);
            if (messages.length !== 4) {
                return `${messages.length} messages: ${messages.join(' | ')}`;
            }
            for (let index = 0; index < 4; index += 1) {
                if (!messages[index].includes(`step ${index + 1}`)) {
                    return `message ${index + 1} does not name its step: ${messages[index]}`;
                }
            }
            return Aloe.validate(registered).length === 0 ? null : `the sample is invalid: ${Aloe.validate(registered)}`;
        });

        check('show all renders every step as text', () => {
            Aloe.showAll(true);
            const text = document.getElementById('all-steps').textContent;
            Aloe.showAll(false);
            if (text.includes('[object')) {
                return 'an element was written as text';
            }
            if (!text.includes('The ACK frees the entry.') || !text.includes('Self-test sample')) {
                return 'the sample trace is missing';
            }
            return null;
        });

        check('formatValue', () => {
            const cases = [['rto', 200000, '200 ms'], ['srtt', 10500, '10.5 ms'], ['cwnd', 14480, '14480'],
                ['state', null, '—']];
            for (const [key, value, expected] of cases) {
                if (Aloe.formatValue(key, value) !== expected) {
                    return `${key} ${value} gives ${Aloe.formatValue(key, value)}`;
                }
            }
            return null;
        });

        check('a broken registration is reported', () => {
            const before = Aloe.errors();
            Aloe.trace({});
            const after = Aloe.errors();
            Aloe.restoreErrors(before);
            if (after.length !== before.length + 1) {
                return `${after.length - before.length} errors added`;
            }
            if (!Aloe.traces().some((trace) => trace.id === 'sample')) {
                return 'the sample is gone';
            }
            return null;
        });

        check('an invalid trace is named and not registered', () => {
            const before = Aloe.errors();
            Aloe.trace({id: 'broken', lanes: ['peer'], steps: [{lane: 'nowhere', call: 'A::a', at: 'x', text: 't'}]});
            Aloe.trace({id: 'empty', lanes: ['peer'], steps: []});
            const added = Aloe.errors().slice(before.length);
            const shown = document.getElementById('errors').textContent;
            Aloe.restoreErrors(before);
            if (Aloe.traces().some((trace) => trace.id === 'broken' || trace.id === 'empty')) {
                return 'an invalid trace was registered';
            }
            if (!added.some((line) => line.startsWith('traces/broken.js')) ||
                !added.some((line) => line.startsWith('traces/empty.js'))) {
                return `the errors do not name the files: ${added.join(' | ')}`;
            }
            return shown.includes('traces/broken.js') ? null : '#errors does not show it';
        });

        check('a trace file that did not register is named', () => {
            const missing = Aloe.unregistered(['traces/sample.js', 'traces/lost.js'], ['sample']);
            return missing.length === 1 && missing[0].startsWith('traces/lost.js')
                ? null : `found ${missing.join(' | ')}`;
        });

        const result = document.getElementById('selftest-result');
        result.textContent = failures.length === 0 ? `PASS ${count}` : failures.join('\n');
        result.hidden = false;
        return 'sample';
    }

    window.AloeSelftest = run;
})();
