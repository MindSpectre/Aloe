// The design page's engine: the registry the data files call, the state each step leaves, and the rendering of the
// map, the trace picker, the lanes, the state and the step bar. Plain JavaScript, no libraries, opened from file://.
// The data files are one call each, Aloe.<name>(<strict JSON>); scripts/check-design-traces.py reads them too and
// follows stateAt's rule.
(function () {
    'use strict';

    const LINK_BASE = 'https://github.com/MindSpectre/Aloe/blob/main/';

    /// The lanes a trace may declare, in the order they are drawn; `module` picks the colour, as on the map.
    const LANES = {
        peer: {label: 'Peer', module: 'peer', title: 'The wire and the other end, in the script\'s notation'},
        app: {label: 'App', module: 'app', title: 'The program\'s loop, or a task'},
        runtime: {label: 'Runtime', module: 'runtime', title: 'The shard\'s step, Streams, the run queue'},
        queue: {label: 'ShardQueue', module: 'loop', title: 'loop::ShardQueue and the device under it'},
        ipv4: {label: 'Ipv4', module: 'net', title: 'net::Ipv4: input, routing, neighbours, output'},
        stack: {label: 'tcp::Stack', module: 'tcp', title: 'The façade: process, poll_event, flush'},
        receiver: {label: 'Receiver', module: 'tcp', title: 'What a datagram does to a connection, and consume'},
        lifecycle: {label: 'Lifecycle', module: 'tcp', title: 'The table and every change of state'},
        ack: {label: 'AckProcessor', module: 'tcp', title: 'What an ACK does to the send side'},
        transmitter: {label: 'Transmitter', module: 'tcp', title: 'Every segment that leaves, the queue, the timers'},
        wheel: {label: 'TimerWheel', module: 'loop', title: 'loop::TimerWheel'},
    };
    const LANE_ORDER = Object.keys(LANES);

    const GROUPS = {
        connection: 'Connection',
        congestion: 'Congestion',
        rtt: 'Round trip',
        timers: 'Timers',
        retransmission: 'Retransmission queue',
        receive: 'Receive',
        events: 'Events and lists',
        packets: 'Packets',
        shard: 'Shard',
    };

    /// Keys whose values are microseconds.
    const DURATION_KEYS = new Set(['srtt', 'rto', 'reordering_window']);

    const registry = {
        map: null,
        traces: [],
        seen: new Set(),  // every id a trace file registered, refused or not
        captured: {stack: new Set(), connection: new Set()},
        errors: [],
    };
    const view = {trace: null, step: 0, mapView: 'reduced', mapSelected: null, showAll: false};

    // ---------------------------------------------------------------------------------------------------------------
    // Pure functions: the self-test checks these.

    function clone(value) {
        return value === undefined ? undefined : JSON.parse(JSON.stringify(value));
    }

    /// Applies one `set` to a state: each key replaced, a null value deleting it.
    function apply(state, set) {
        for (const [group, keys] of Object.entries(set || {})) {
            const target = state[group] || (state[group] = {});
            for (const [key, value] of Object.entries(keys || {})) {
                if (value === null) {
                    delete target[key];
                } else {
                    target[key] = clone(value);
                }
            }
            if (Object.keys(target).length === 0) {
                delete state[group];
            }
        }
        return state;
    }

    /// The state after step `index` (0-based); -1 is the initial state.
    function stateAt(trace, index) {
        const state = apply({}, trace.initial || {});
        const last = Math.min(index, (trace.steps || []).length - 1);
        for (let position = 0; position <= last; position += 1) {
            apply(state, trace.steps[position].set);
        }
        return state;
    }

    /// The "group.key" names whose value step `index` changed from the state before it.
    function changedAt(trace, index) {
        const before = stateAt(trace, index - 1);
        const after = stateAt(trace, index);
        const changed = new Set();
        for (const group of new Set([...Object.keys(before), ...Object.keys(after)])) {
            const a = before[group] || {};
            const b = after[group] || {};
            for (const key of new Set([...Object.keys(a), ...Object.keys(b)])) {
                if (JSON.stringify(a[key]) !== JSON.stringify(b[key])) {
                    changed.add(`${group}.${key}`);
                }
            }
        }
        return changed;
    }

    /// "group.key" back into its two parts; a key may hold dots itself (`snd.una`), a group never does.
    function splitName(name) {
        const dot = name.indexOf('.');
        return [name.slice(0, dot), name.slice(dot + 1)];
    }

    /// Whether the value of `key` at step `index` was compared with a run of the trace's script: the step completes a
    /// script line, the capture records the key, and a connection's key only while the connection has a descriptor,
    /// the trace's `bound` (a passive open's connection appears at its accept).
    function checkedAt(trace, index, key) {
        const step = (trace.steps || [])[index];
        if (!step || step.line === undefined || !trace.script) {
            return false;
        }
        if (registry.captured.stack.has(key)) {
            return true;
        }
        const bound = trace.bound;
        return registry.captured.connection.has(key) && Array.isArray(bound) && step.line >= bound[0] &&
               step.line <= bound[1];
    }

    /// The "group.key" names step `index` deleted: changed, and no longer in the state.
    function removedAt(trace, index) {
        const state = stateAt(trace, index);
        return [...changedAt(trace, index)].filter((name) => {
            const [group, key] = splitName(name);
            return !(state[group] && key in state[group]);
        });
    }

    /// The trace files the page loaded, `sources` as their src attributes, whose trace never registered: a JSON or
    /// script error, which a browser reports from file:// without the file's name.
    function unregistered(sources, ids) {
        return sources.filter((source) => !ids.includes(source.replace(/^traces\//, '').replace(/\.js$/, '')))
            .map((source) => `${source} did not register: a JSON or script error in it`);
    }

    /// `#id/n` (n 1-based) to a trace and a 0-based step, clamped: an unknown trace is the first, step 0.
    function parseHash(hash, traces) {
        if (!traces || traces.length === 0) {
            return {trace: null, step: 0};
        }
        const [id, number] = String(hash || '').replace(/^#/, '').split('/');
        const trace = traces.find((candidate) => candidate.id === id);
        if (!trace) {
            return {trace: traces[0].id, step: 0};
        }
        const last = Math.max(0, (trace.steps || []).length - 1);
        const parsed = Number.parseInt(number, 10);
        const step = Number.isNaN(parsed) ? 0 : Math.min(Math.max(parsed - 1, 0), last);
        return {trace: trace.id, step};
    }

    /// The transitive reduction: an edge goes when another path joins its ends.
    function reduce(edges) {
        const successors = new Map();
        for (const edge of edges) {
            if (!successors.has(edge.from)) {
                successors.set(edge.from, []);
            }
            successors.get(edge.from).push(edge.to);
        }
        function reaches(from, to, skipped) {
            const seen = new Set();
            const stack = (successors.get(from) || []).filter((next) => next !== skipped);
            while (stack.length > 0) {
                const node = stack.pop();
                if (node === to) {
                    return true;
                }
                if (!seen.has(node)) {
                    seen.add(node);
                    stack.push(...(successors.get(node) || []));
                }
            }
            return false;
        }
        return edges.filter((edge) => !reaches(edge.from, edge.to, edge.to));
    }

    /// What is wrong with a trace, one message per problem, each naming its step.
    function validate(trace) {
        const messages = [];
        const lanes = Array.isArray(trace.lanes) ? trace.lanes : [];
        if (!Array.isArray(trace.steps) || trace.steps.length === 0) {
            messages.push('no steps');
        }
        for (const lane of lanes) {
            if (!LANES[lane]) {
                messages.push(`lane ${lane} is not one the page knows`);
            }
        }
        (trace.steps || []).forEach((step, index) => {
            const where = `step ${index + 1}`;
            if (!lanes.includes(step.lane)) {
                messages.push(`${where}: lane ${step.lane} not declared`);
            }
            if (step.from !== undefined && !lanes.includes(step.from)) {
                messages.push(`${where}: from ${step.from} not declared`);
            }
            for (const field of ['call', 'at', 'text']) {
                if (typeof step[field] !== 'string' || step[field] === '') {
                    messages.push(`${where}: no ${field}`);
                }
            }
            for (const group of Object.keys(step.set || {})) {
                if (!GROUPS[group]) {
                    messages.push(`${where}: unknown group ${group}`);
                }
            }
        });
        return messages;
    }

    function formatValue(key, value) {
        if (value === null || value === undefined) {
            return '—';
        }
        if (DURATION_KEYS.has(key) && typeof value === 'number') {
            const ms = value / 1000;
            return `${Number.isInteger(ms) ? ms : Number(ms.toFixed(2))} ms`;
        }
        if (typeof value === 'boolean') {
            return value ? 'yes' : 'no';
        }
        return String(value);
    }

    function link(path) {
        return LINK_BASE + path;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Registration and errors.

    function report(message) {
        registry.errors.push(message);
        renderErrors();
    }

    function renderErrors() {
        const box = document.getElementById('errors');
        if (!box) {
            return;
        }
        box.replaceChildren(...registry.errors.map((message) => element('p', {}, message)));
        box.hidden = registry.errors.length === 0;
    }

    function registerTrace(data) {
        if (!data || typeof data !== 'object' || typeof data.id !== 'string' || data.id === '') {
            report('a trace was registered without an id');
            return;
        }
        registry.seen.add(data.id);
        if (!Array.isArray(data.steps) || !Array.isArray(data.lanes)) {
            report(`traces/${data.id}.js: no steps or no lanes; not loaded`);
            return;
        }
        if (registry.traces.some((trace) => trace.id === data.id)) {
            report(`traces/${data.id}.js: a second trace with this id; not loaded`);
            return;
        }
        const problems = validate(data);
        if (problems.length > 0) {  // a trace the page cannot draw is named and left out, so the others still work
            problems.forEach((message) => report(`traces/${data.id}.js: ${message}; not loaded`));
            return;
        }
        registry.traces.push(data);
    }

    window.addEventListener('error', (event) => {
        const file = String(event.filename || '').split('/').pop() || 'the page';
        report(`${file}:${event.lineno || 0}: ${event.message}`);
    });

    // ---------------------------------------------------------------------------------------------------------------
    // Rendering helpers.

    function element(tag, attributes, ...children) {
        const node = document.createElement(tag);
        for (const [name, value] of Object.entries(attributes || {})) {
            if (value === undefined || value === null || value === false) {
                continue;
            }
            if (name === 'class') {
                node.className = value;
            } else if (name === 'style') {
                node.style.cssText = value;
            } else if (name.startsWith('on')) {
                node.addEventListener(name.slice(2), value);
            } else {
                node.setAttribute(name, value === true ? '' : value);
            }
        }
        for (const child of children.flat()) {
            if (child !== null && child !== undefined && child !== false) {
                node.append(child instanceof Node ? child : document.createTextNode(String(child)));
            }
        }
        return node;
    }

    function codeLink(path, label) {
        return element('a', {href: link(path), class: 'code-link', target: '_blank', rel: 'noopener'}, label || path);
    }

    function currentTrace() {
        return registry.traces.find((trace) => trace.id === view.trace) || null;
    }

    function shortCall(call) {
        const parts = String(call).split('::');
        return parts.length > 1 ? `${parts[parts.length - 2]}::${parts[parts.length - 1]}` : call;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // The map. The drawing lives in drawMap; until map.js is loaded the section says so.

    function renderMap() {
        const canvas = document.getElementById('map-canvas');
        if (!canvas) {
            return;
        }
        if (!registry.map) {
            canvas.replaceChildren(element('p', {class: 'missing'},
                'The map\'s data, map.js, is not loaded.'));
            return;
        }
        canvas.replaceChildren(drawMap(registry.map, view.mapView));
    }

    const SVG = 'http://www.w3.org/2000/svg';

    function svg(tag, attributes, ...children) {
        const node = document.createElementNS(SVG, tag);
        for (const [name, value] of Object.entries(attributes || {})) {
            if (value !== undefined && value !== null) {
                node.setAttribute(name, value);
            }
        }
        for (const child of children.flat()) {
            if (child !== null && child !== undefined) {
                node.append(child instanceof Node ? child : document.createTextNode(String(child)));
            }
        }
        return node;
    }

    /// Every node of the map: modules, third parties and consumers, with the hue class and the tag under the name.
    function mapNodes(map) {
        const nodes = new Map();
        for (const module of map.modules || []) {
            nodes.set(module.id, {id: module.id, label: module.id, kind: module.kind, tag: module.kind,
                hue: ['fabric', 'frames', 'scenario'].includes(module.id) ? 'fixture' : module.id, data: module,
                type: 'module'});
        }
        for (const external of map.external || []) {
            nodes.set(external.id, {id: external.id, label: external.label, kind: 'external',
                tag: external.note || 'third party', hue: 'external', data: external, type: 'external'});
        }
        for (const consumer of map.consumers || []) {
            nodes.set(consumer.id, {id: consumer.id, label: consumer.label, kind: consumer.kind, tag: consumer.kind,
                hue: 'consumer', data: consumer, type: 'consumer'});
        }
        return nodes;
    }

    /// Where each known node sits across the map, 0 to 1: the bricks' spine in the middle, what the runtime adds on the
    /// left, the fixtures and the DPDK backend on the right. A row with a node not named here is laid out by itself.
    const PLACES = {
        stdexec: 0.1, quill: 0.26, gtest: 0.6, dpdk: 0.92,
        execution: 0.1, core: 0.4, wire: 0.7,
        log: 0.22, stream: 0.52, device: 0.7,
        loop: 0.4, fabric: 0.6, frames: 0.76, ethdev: 0.92,
        net: 0.4,
        tcp: 0.4,
        runtime: 0.2, scenario: 0.68,
        'example:hello': 0.04, 'example:ethernet_echo': 0.19, 'example:tcp_echo_tasks': 0.34,
        'example:tcp_echo': 0.5, 'example:ping_responder': 0.65, 'benchmark:tick_to_trade': 0.8,
    };

    /// Rows bottom to top: third parties, then modules by their longest path down to a module with no module links,
    /// then the consumers; across, by PLACES, or by the mean position of what a node links.
    function layoutMap(nodes, edges) {
        const moduleIds = [...nodes.values()].filter((node) => node.type === 'module').map((node) => node.id);
        const rank = new Map();
        function rankOf(id, trail) {
            if (rank.has(id)) {
                return rank.get(id);
            }
            if (trail.has(id)) {
                return 0;
            }
            trail.add(id);
            const below = edges.filter((edge) => edge.from === id && moduleIds.includes(edge.to))
                .map((edge) => rankOf(edge.to, trail) + 1);
            const value = below.length > 0 ? Math.max(...below) : 0;
            rank.set(id, value);
            return value;
        }
        moduleIds.forEach((id) => rankOf(id, new Set()));
        const top = Math.max(0, ...rank.values()) + 2;
        const rows = [];
        for (const node of nodes.values()) {
            node.row = node.type === 'external' ? 0 : node.type === 'consumer' ? top : rank.get(node.id) + 1;
            (rows[node.row] = rows[node.row] || []).push(node);
        }
        const width = 1120;
        const margin = 24;
        function place(row) {
            row.forEach((node, index) => {
                node.x = margin + (index + 0.5) * ((width - 2 * margin) / row.length);
            });
        }
        rows.forEach((row) => row && place(row));
        const placed = (row) => row.every((node) => PLACES[node.id] !== undefined);
        for (let pass = 0; pass < 6; pass += 1) {
            rows.forEach((row) => {
                if (!row || placed(row)) {
                    return;
                }
                const centre = (node) => {
                    const linked = edges.filter((edge) => edge.from === node.id || edge.to === node.id)
                        .map((edge) => nodes.get(edge.from === node.id ? edge.to : edge.from))
                        .filter((other) => other && other.row !== node.row);
                    return linked.length === 0 ? node.x : linked.reduce((sum, other) => sum + other.x, 0) / linked.length;
                };
                const order = row.map((node) => ({node, at: centre(node)})).sort((a, b) => a.at - b.at);
                row.splice(0, row.length, ...order.map((entry) => entry.node));
                place(row);
            });
        }
        rows.forEach((row) => {
            if (row && placed(row)) {
                row.forEach((node) => {
                    node.x = margin + PLACES[node.id] * (width - 2 * margin);
                });
            }
        });
        return {rows, width};
    }

    function drawMap(map, which) {
        const nodes = mapNodes(map);
        const declared = (map.edges || []).filter((edge) => nodes.has(edge.from) && nodes.has(edge.to));
        const edges = which === 'declared' ? declared : reduce(declared);
        const {rows, width} = layoutMap(nodes, reduce(declared));  // the same places in both views
        const nodeWidth = 124;
        const nodeHeight = 40;
        const rowGap = 76;
        const height = rows.length * rowGap + 24;
        for (const node of nodes.values()) {
            node.y = height - 20 - nodeHeight - node.row * rowGap;
        }
        const selected = view.mapSelected;
        const touches = (edge, id) => edge.from === id || edge.to === id;
        const paths = edges.map((edge) => {
            const from = nodes.get(edge.from);
            const to = nodes.get(edge.to);
            const x1 = from.x;
            const y1 = from.y + nodeHeight;
            const x2 = to.x;
            const y2 = to.y - 2;
            const bend = Math.max(24, (y2 - y1) / 2);
            const hot = selected && touches(edge, selected);
            return svg('g', {class: `edge m-${from.hue}${hot ? ' hot' : ''}`, 'data-from': edge.from, 'data-to': edge.to},
                svg('path', {d: `M ${x1} ${y1} C ${x1} ${y1 + bend} ${x2} ${y2 - bend} ${x2} ${y2}`}),
                svg('polygon', {points: `${x2 - 4},${y2 - 8} ${x2 + 4},${y2 - 8} ${x2},${y2}`}));
        });
        const boxes = [...nodes.values()].map((node) => {
            const x = node.x - nodeWidth / 2;
            const group = svg('g', {
                class: `node m-${node.hue} kind-${node.kind}${selected === node.id ? ' selected' : ''}`,
                tabindex: '0', role: 'button', 'data-id': node.id,
                'aria-label': `${node.label}, ${node.tag}`,
            },
            svg('rect', {x, y: node.y, width: nodeWidth, height: nodeHeight, rx: 6}),
            svg('rect', {class: 'accent', x, y: node.y, width: 4, height: nodeHeight, rx: 2}),
            svg('text', {class: 'name', x: node.x + 2, y: node.y + 17, 'text-anchor': 'middle'}, node.label),
            svg('text', {class: 'tag', x: node.x + 2, y: node.y + 31, 'text-anchor': 'middle'}, node.tag));
            group.addEventListener('click', () => selectModule(node.id));
            group.addEventListener('keydown', (event) => {
                if (event.key === 'Enter' || event.key === ' ') {
                    event.preventDefault();
                    selectModule(node.id);
                }
            });
            group.addEventListener('mouseenter', () => heat(group.ownerSVGElement, node.id));
            group.addEventListener('mouseleave', () => heat(group.ownerSVGElement, view.mapSelected));
            return group;
        });
        const total = which === 'declared' ? declared.length : edges.length;
        const drawing = svg('svg', {
            viewBox: `0 0 ${width} ${height}`, class: `map${selected ? ' focused' : ''}`,
            'aria-label': `The modules, third parties and consumers, bottom to top by what they link; ${total} links.`,
        }, svg('g', {class: 'edges'}, paths), svg('g', {class: 'nodes'}, boxes));
        const caption = which === 'declared'
            ? `Every module-level link CMake declares (target_link_libraries), ${declared.length} in all. `
            : `The layering: the ${edges.length} links no other path implies, of the ${declared.length} CMake declares. `;
        return element('figure', {class: 'map-figure'}, drawing,
            element('figcaption', {}, caption, 'Each arrow points from a module to one it links. The bricks, ',
                element('code', {}, 'loop'), ', ', element('code', {}, 'net'), ' and ', element('code', {}, 'tcp'),
                ', are plain calls a program loops over; the runtime is built only from them. Click a box for its ',
                'sub-targets and what brings each link.'));
    }

    /// Lights the edges of `id` and dims the rest; none lit when `id` is null.
    function heat(drawing, id) {
        if (!drawing) {
            return;
        }
        drawing.classList.toggle('focused', Boolean(id));
        drawing.querySelectorAll('.edge').forEach((edge) => {
            edge.classList.toggle('hot', Boolean(id) && (edge.dataset.from === id || edge.dataset.to === id));
        });
    }

    function selectModule(id) {
        view.mapSelected = view.mapSelected === id ? null : id;
        renderMap();
        renderMapCard();
    }

    function renderMapCard() {
        const card = document.getElementById('map-card');
        const map = registry.map;
        const id = view.mapSelected;
        if (!card || !map || !id) {
            if (card) {
                card.hidden = true;
            }
            return;
        }
        const node = mapNodes(map).get(id);
        const data = node.data;
        const out = (map.edges || []).filter((edge) => edge.from === id);
        const into = (map.edges || []).filter((edge) => edge.to === id);
        const linkLine = (edge, other) => element('li', {}, element('code', {}, other),
            edge.via && edge.via.length > 0 ? ` through ${edge.via.join(', ')}` : '');
        card.replaceChildren(...[
            element('h3', {}, node.label, ' ', element('span', {class: `lane-chip m-${node.hue}`}, node.tag)),
            data.summary ? element('p', {}, data.summary) : null,
            data.page ? element('p', {}, codeLink(data.page)) : null,
            data.via ? element('p', {}, 'Linked as ', element('code', {}, data.via)) : null,
            data.types && data.types.length > 0 ? [element('h4', {}, 'Known for'),
                element('ul', {}, data.types.map((type) => element('li', {}, type)))] : null,
            data.subtargets && data.subtargets.length > 0 ? [element('h4', {}, 'Sub-targets'),
                element('p', {class: 'subtargets'}, data.subtargets.join(' · '))] : null,
            out.length > 0 ? [element('h4', {}, `Links (${out.length})`),
                element('ul', {}, out.map((edge) => linkLine(edge, edge.to)))] : null,
            into.length > 0 ? [element('h4', {}, `Linked by (${into.length})`),
                element('ul', {}, into.map((edge) => linkLine(edge, edge.from)))] : null,
        ].flat().filter(Boolean));
        card.hidden = false;
    }

    // ---------------------------------------------------------------------------------------------------------------
    // The trace: picker, lanes, state, step bar.

    function renderPicker() {
        const picker = document.getElementById('trace-picker');
        picker.replaceChildren(...registry.traces.map((trace) =>
            element('option', {value: trace.id, selected: trace.id === view.trace}, trace.title || trace.id)));
        picker.disabled = registry.traces.length === 0;
    }

    function renderSource(trace) {
        const summary = document.getElementById('trace-summary');
        const source = document.getElementById('trace-source');
        summary.textContent = trace ? trace.summary || '' : 'No trace is loaded.';
        source.replaceChildren();
        if (!trace) {
            return;
        }
        if (trace.script) {
            source.append('Follows ', codeLink(trace.script, trace.script.split('/').slice(-2).join('/')),
                ', which the scenario tests run', trace.descriptor !== null && trace.descriptor !== undefined
                    ? `; the connection is descriptor ${trace.descriptor}.` : '.');
        } else if (trace.test) {
            source.append('Follows ', codeLink(trace.test.file, `${trace.test.name}`), ' in ',
                trace.test.file.split('/').pop(), '; every value is read from the code.');
        }
    }

    function renderLanes(trace) {
        const pane = document.getElementById('lanes');
        if (!trace) {
            pane.replaceChildren(element('p', {class: 'missing'}, 'No trace is loaded.'));
            return;
        }
        const lanes = trace.lanes;
        const columns = `var(--step-gutter) repeat(${lanes.length}, minmax(var(--lane-min), 1fr))`;
        const head = element('div', {class: 'lane-row lane-head', style: `grid-template-columns: ${columns}`},
            element('div', {class: 'gutter'}, '#'),
            lanes.map((lane) => element('div', {
                class: `lane-name m-${LANES[lane].module}`, title: LANES[lane].title,
            }, LANES[lane].label)));
        const rows = trace.steps.map((step, index) => laneRow(trace, step, index, columns));
        pane.replaceChildren(element('div', {class: 'lane-grid', style: `--lanes: ${lanes.length}`}, head, rows));
        const current = pane.querySelector('.lane-row.current');
        if (current) {
            const top = current.offsetTop - pane.clientHeight / 3;
            const dot = current.querySelector('.dot');
            // On a narrow screen the lanes scroll sideways too: the current step's dot is brought to the middle.
            const left = dot ? dot.offsetLeft + dot.offsetWidth / 2 - pane.clientWidth / 2 : 0;
            pane.scrollTo({top: Math.max(0, top), left: Math.max(0, left), behavior: 'auto'});
        }
    }

    function laneRow(trace, step, index, columns) {
        const lanes = trace.lanes;
        const at = lanes.indexOf(step.lane) + 2;  // grid column, after the gutter
        const from = step.from !== undefined ? lanes.indexOf(step.from) + 2 : null;
        const state = index === view.step ? 'current' : index < view.step ? 'past' : 'future';
        const module = LANES[step.lane] ? LANES[step.lane].module : 'app';
        const children = [element('div', {class: 'gutter', style: 'grid-column: 1'}, String(index + 1))];
        lanes.forEach((lane, position) => children.push(
            element('div', {class: 'lifeline', style: `grid-column: ${position + 2}`})));
        if (from !== null && from > 1 && from !== at) {
            const left = Math.min(from, at);
            const right = Math.max(from, at);
            children.push(element('div', {
                class: `arrow ${from < at ? 'to-right' : 'to-left'} m-${module}`,
                style: `grid-column: ${left} / ${right + 1}; --cols: ${right - left + 1}`,
            }));
        }
        children.push(element('div', {class: `dot m-${module}`, style: `grid-column: ${at}`}));
        // The call's name starts at its dot and runs right over three lanes, or ends at its dot near the right edge.
        const span = Math.min(3, lanes.length);
        const room = lanes.length + 2 - at;
        const right = room < span;
        const first = right ? Math.max(2, at - span + 1) : at;
        const last = right ? at + 1 : at + span;
        children.push(element('div', {
            class: `call${right ? ' right' : ''}`,
            style: `grid-column: ${first} / ${last}; --span: ${last - first}`,
            title: step.call,
        }, shortCall(step.call), step.line !== undefined ? element('span', {class: 'line-tag'}, `L${step.line}`) : null));
        if (step.wire) {
            children.push(element('div', {class: `wire ${step.wire.dir}`, style: `grid-column: 2 / ${lanes.length + 2}`},
                `${step.wire.dir === 'in' ? '<' : '>'} ${step.wire.segment}`));
        }
        return element('div', {
            class: `lane-row step ${state}${step.wire ? ' has-wire' : ''}`,
            style: `grid-template-columns: ${columns}`,
            role: 'button',
            tabindex: '-1',
            'aria-label': `Step ${index + 1}: ${step.call}`,
            onclick: () => go(trace.id, index),
        }, children);
    }

    function renderState(trace) {
        const pane = document.getElementById('state');
        if (!trace) {
            pane.replaceChildren();
            return;
        }
        const step = trace.steps[view.step];
        const state = stateAt(trace, view.step);
        const changed = changedAt(trace, view.step);
        const sections = Object.keys(GROUPS).filter((group) => state[group]).map((group) => {
            const entries = Object.entries(state[group]);
            return element('section', {class: 'group'},
                element('h3', {}, GROUPS[group]),
                element('dl', {}, entries.map(([key, value]) => {
                    const isChanged = changed.has(`${group}.${key}`);
                    const isChecked = checkedAt(trace, view.step, key);
                    const wide = Array.isArray(value) && value.some((row) => row && typeof row === 'object');
                    return element('div', {class: `entry${isChanged ? ' changed' : ''}${wide ? ' wide' : ''}`},
                        element('dt', {}, key,
                            isChecked ? element('span', {class: 'checked-mark', title: `Checked against line ${
                                step.line} of the script's capture`}, '✓') : null),
                        element('dd', {}, renderValue(key, value)));
                })));
        });
        const removed = removedAt(trace, view.step);
        if (removed.length > 0) {
            sections.push(element('section', {class: 'group removed'}, element('h3', {}, 'Gone at this step'),
                element('p', {}, removed.join(', '))));
        }
        sections.push(trace.script
            ? element('p', {class: 'legend'},
                element('span', {class: 'legend-changed'}, 'changed by this step'), ' · ',
                element('span', {class: 'checked-mark'}, '✓'),
                ' recorded by a run of the script at this line · the rest is read from the code')
            : element('p', {class: 'legend'},
                element('span', {class: 'legend-changed'}, 'changed by this step'),
                ' · no script backs this trace: every value is read from the code'));
        pane.replaceChildren(...sections);
    }

    function renderValue(key, value) {
        if (Array.isArray(value)) {
            if (value.length === 0) {
                return element('span', {class: 'empty'}, 'empty');
            }
            if (value.every((row) => row && typeof row === 'object')) {
                const columns = [...new Set(value.flatMap((row) => Object.keys(row)))];
                return element('table', {class: 'rows'},
                    element('thead', {}, element('tr', {}, columns.map((column) => element('th', {}, column)))),
                    element('tbody', {}, value.map((row) => element('tr', {}, columns.map((column) => {
                        const cell = row[column];
                        return element('td', {class: typeof cell === 'boolean' ? 'flag' : ''},
                            typeof cell === 'boolean' ? (cell ? '✓' : '') : formatValue(column, cell));
                    })))));
            }
            return value.map((item) => formatValue(key, item)).join(', ');
        }
        if (value && typeof value === 'object') {
            return Object.entries(value).map(([name, item]) => `${name} ${formatValue(name, item)}`).join(' · ');
        }
        return formatValue(key, value);
    }

    function renderStepBar(trace) {
        const bar = document.getElementById('step-bar');
        if (!trace) {
            bar.replaceChildren();
            return;
        }
        const step = trace.steps[view.step];
        const total = trace.steps.length;
        const lane = LANES[step.lane];
        bar.replaceChildren(
            element('div', {class: 'step-nav'},
                element('button', {type: 'button', onclick: () => go(trace.id, view.step - 1), disabled: view.step === 0,
                    'aria-label': 'Previous step'}, '←'),
                element('span', {class: 'counter'}, `Step ${view.step + 1} / ${total}`),
                element('button', {type: 'button', onclick: () => go(trace.id, view.step + 1),
                    disabled: view.step === total - 1, 'aria-label': 'Next step'}, '→')),
            element('div', {class: 'step-body'},
                element('p', {class: 'step-call'},
                    element('span', {class: `lane-chip m-${lane ? lane.module : 'app'}`}, lane ? lane.label : step.lane),
                    element('code', {}, step.call), ' ', codeLink(step.at),
                    step.line !== undefined && trace.script
                        ? element('a', {class: 'line-link', href: `${link(trace.script)}#L${step.line}`, target: '_blank',
                            rel: 'noopener'}, `script line ${step.line}`) : null),
                step.wire ? element('p', {class: `step-wire ${step.wire.dir}`},
                    `${step.wire.dir === 'in' ? '<' : '>'} ${step.wire.segment}`) : null,
                element('p', {class: 'step-text'}, step.text),
                step.see ? element('p', {class: 'step-see'}, 'The rule: ', codeLink(step.see)) : null));
    }

    function renderTrace() {
        const trace = currentTrace();
        renderPicker();
        try {
            renderSource(trace);
            renderLanes(trace);
            renderState(trace);
            renderStepBar(trace);
        } catch (error) {
            report(`traces/${view.trace}.js: ${error && error.message}`);  // the picker still reaches the others
        }
    }

    function renderAll() {
        const section = document.getElementById('all-steps');
        section.replaceChildren(element('h2', {}, 'Every trace, every step'),
            ...registry.traces.map((trace) => element('article', {class: 'all-trace'},
                element('h3', {}, trace.title || trace.id),
                element('p', {class: 'summary'}, trace.summary || ''),
                trace.script ? element('p', {class: 'source'}, 'Script: ', codeLink(trace.script)) : null,
                element('ol', {}, trace.steps.map((step, index) => {
                    const state = stateAt(trace, index);
                    const changes = [...changedAt(trace, index)].map((name) => {
                        const [group, key] = splitName(name);
                        const value = state[group] ? state[group][key] : undefined;
                        return value === undefined ? `${key} gone`
                            : `${key} = ${Array.isArray(value) ? `${value.length} rows` : formatValue(key, value)}`;
                    });
                    return element('li', {},
                        element('p', {class: 'step-call'},
                            element('span', {class: `lane-chip m-${LANES[step.lane] ? LANES[step.lane].module : 'app'}`},
                                LANES[step.lane] ? LANES[step.lane].label : step.lane),
                            element('code', {}, step.call), ' ', codeLink(step.at),
                            step.line !== undefined ? element('span', {class: 'line-tag'}, `line ${step.line}`) : null),
                        step.wire ? element('p', {class: `step-wire ${step.wire.dir}`},
                            `${step.wire.dir === 'in' ? '<' : '>'} ${step.wire.segment}`) : null,
                        element('p', {}, step.text),
                        changes.length > 0 ? element('p', {class: 'changes'}, changes.join(' · ')) : null);
                })))));
    }

    // ---------------------------------------------------------------------------------------------------------------
    // Navigation, keys, theme.

    function go(id, step) {
        const trace = registry.traces.find((candidate) => candidate.id === id);
        if (!trace) {
            return;
        }
        view.trace = id;
        view.step = Math.min(Math.max(step, 0), trace.steps.length - 1);
        const hash = `#${id}/${view.step + 1}`;
        if (location.hash !== hash) {
            history.replaceState(null, '', `${location.pathname}${location.search}${hash}`);
        }
        renderTrace();
    }

    function setShowAll(on) {
        view.showAll = on;
        document.getElementById('show-all').setAttribute('aria-pressed', String(on));
        document.getElementById('all-steps').hidden = !on;
        document.getElementById('trace-section').hidden = on;
        document.getElementById('map-section').hidden = on;
        if (on) {
            renderAll();
        }
    }

    function setTheme(theme) {
        if (theme === 'light' || theme === 'dark') {
            document.documentElement.setAttribute('data-theme', theme);
        } else {
            document.documentElement.removeAttribute('data-theme');
        }
    }

    function storedTheme() {
        try {
            return localStorage.getItem('aloe-design-theme');
        } catch {
            return null;
        }
    }

    function toggleTheme() {
        const current = document.documentElement.getAttribute('data-theme')
            || (matchMedia('(prefers-color-scheme: dark)').matches ? 'dark' : 'light');
        const next = current === 'dark' ? 'light' : 'dark';
        setTheme(next);
        try {
            localStorage.setItem('aloe-design-theme', next);
        } catch {
            // A private window or blocked storage: the toggle still works for this visit.
        }
    }

    function onKey(event) {
        if (event.target && ['SELECT', 'INPUT', 'TEXTAREA'].includes(event.target.tagName)) {
            return;
        }
        if (event.key === 'Escape' && view.mapSelected) {
            view.mapSelected = null;
            renderMap();
            renderMapCard();
            return;
        }
        const trace = currentTrace();
        if (!trace || view.showAll) {
            return;
        }
        const moves = {ArrowRight: 1, ArrowDown: 1, j: 1, ArrowLeft: -1, ArrowUp: -1, k: -1};
        if (event.key in moves) {
            event.preventDefault();
            go(trace.id, view.step + moves[event.key]);
        } else if (event.key === 'Home') {
            go(trace.id, 0);
        } else if (event.key === 'End') {
            go(trace.id, trace.steps.length - 1);
        }
    }

    function start() {
        const query = new URLSearchParams(location.search);
        setTheme(query.get('theme') || storedTheme());
        // The controls first, so a trace that fails to draw never leaves the page without them.
        document.getElementById('trace-picker').addEventListener('change', (event) => go(event.target.value, 0));
        document.getElementById('show-all').addEventListener('click', () => setShowAll(!view.showAll));
        document.getElementById('theme').addEventListener('click', toggleTheme);
        document.querySelectorAll('#map-section [data-view]').forEach((button) => button.addEventListener('click', () => {
            view.mapView = button.dataset.view;
            document.querySelectorAll('#map-section [data-view]').forEach((other) =>
                other.setAttribute('aria-pressed', String(other === button)));
            renderMap();
        }));
        document.addEventListener('keydown', onKey);
        window.addEventListener('hashchange', () => {
            const next = parseHash(location.hash, registry.traces);
            if (next.trace !== view.trace || next.step !== view.step) {
                go(next.trace, next.step);
            }
        });

        let selected = null;
        if (query.has('selftest') && typeof window.AloeSelftest === 'function') {
            selected = window.AloeSelftest();
        }
        const sources = [...document.querySelectorAll('script[src^="traces/"]')].map((script) =>
            script.getAttribute('src'));
        unregistered(sources, [...registry.seen]).forEach(report);
        if (query.get('map') === 'declared') {
            view.mapView = 'declared';
            document.querySelectorAll('#map-section [data-view]').forEach((button) =>
                button.setAttribute('aria-pressed', String(button.dataset.view === 'declared')));
        }
        view.mapSelected = query.get('module');
        renderErrors();
        renderMap();
        renderMapCard();
        const parsed = parseHash(location.hash || (selected ? `#${selected}/1` : ''), registry.traces);
        view.trace = parsed.trace;
        view.step = parsed.step;
        renderTrace();
        if (location.hash.length > 1 && !view.mapSelected) {
            document.getElementById('map-details').open = false;  // a link to a step opens on the step, map folded
        }
        if (query.has('all')) {
            setShowAll(true);  // every trace as text, for reading straight through or printing
        }
    }

    window.Aloe = {
        // Registration, called by the data files.
        map(data) {
            registry.map = data;
        },
        trace: registerTrace,
        capturedKeys(keys) {
            registry.captured = {stack: new Set(keys.stack || []), connection: new Set(keys.connection || [])};
        },
        // The engine, for the self-test and for the check's reading of the rules.
        stateAt,
        changedAt,
        removedAt,
        checkedAt,
        parseHash,
        reduce,
        validate,
        formatValue,
        link,
        traces: () => registry.traces.slice(),
        errors: () => registry.errors.slice(),
        restoreErrors(list) {
            registry.errors = list.slice();
            renderErrors();
        },
        unregistered,
        lanes: () => ({...LANES}),
        showAll: setShowAll,
        element,
        start,
    };
})();
