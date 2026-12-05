// Phase 8 demo external script — exercises closures, destructuring, template literals,
// Set/Map, Promise + async/await CPS, classList, dataset, style & event delegation.
'use strict';

const state = {
  count: 0,
  nextTodoId: 3,
  todos: new Map([[1, 'DOM bindings & classList'], [2, 'Async/await CPS lowering']]),
  done: new Set([2]),
  loading: false,
};

const $ = sel => document.querySelector(sel);

function renderCounter(source) {
  $('#count').textContent = String(state.count);
  $('#parity').textContent = state.count % 2 === 0 ? 'even' : 'odd';
  $('#event-log').textContent =
    `${source}: count=${state.count}, clock=${Math.round(performance.now())} ms`;
}

// Event delegation on #counter-card (buttons bubble up from target).
$('#counter-card').addEventListener('click', e => {
  const btn = e.target.closest('button[data-step]');
  if (!btn) return;
  const step = Number(btn.dataset.step ?? 0);
  state.count += step;
  renderCounter(`delegated ${step > 0 ? '+' : ''}${step}`);
});

// Capture listener observes events before they reach the target.
document.addEventListener('click', e => {
  if (e.target.tagName === 'BUTTON') e.target.dataset.clicks = String(Number(e.target.dataset.clicks ?? 0) + 1);
}, true);

function renderTodos() {
  const ul = $('#todos');
  ul.replaceChildren();
  for (const [id, text] of state.todos) {
    const li = document.createElement('li');
    li.dataset.id = String(id);
    li.textContent = text;
    li.classList.toggle('done', state.done.has(id));
    ul.appendChild(li);
  }
  const open = state.todos.size - [...state.done].filter(id => state.todos.has(id)).length;
  $('#todo-stats').textContent = `${open} open / ${state.todos.size} total`;
}

$('#todos').addEventListener('click', e => {
  const li = e.target.closest('li[data-id]');
  if (!li) return;
  const id = Number(li.dataset.id);
  if (state.done.has(id)) state.done.delete(id);
  else state.done.add(id);
  li.classList.toggle('done');
  renderTodos();
});

$('#todo-form').addEventListener('submit', e => {
  e.preventDefault();
  const input = $('#todo-input');
  const text = input.value.trim();
  if (!text) return;
  state.todos.set(state.nextTodoId++, text);
  input.value = '';
  renderTodos();
});

// Theme toggle mutates <body class="dark">: color-only rules skip relayout in Tab.
$('#theme-btn').addEventListener('click', () => {
  const dark = document.body.classList.toggle('dark');
  $('#theme-btn').textContent = dark ? 'Switch to light theme' : 'Switch to dark theme';
});

const wait = ms => new Promise(resolve => setTimeout(resolve, ms));

async function fetchCommits() {
  if (state.loading) return;
  state.loading = true;
  const btn = $('#fetch-btn');
  const bar = $('#progress-bar');
  const status = $('#fetch-status');
  btn.disabled = true;
  btn.textContent = 'Fetching...';
  $('#commits').replaceChildren();
  bar.style.width = '0px';
  status.textContent = 'Downloading pack... 0% (virtual fetch started)';
  try {
    for (const pct of [25, 60, 100]) {
      await wait(40);
      bar.style.width = `${Math.round(pct * 2.16)}px`;
      status.textContent = `Downloading pack... ${pct}% (virtual t=${Math.round(performance.now())} ms)`;
    }
    const commits = [
      { hash: 'a81c4e2', msg: 'feat(dom): capture/target/bubble dispatch' },
      { hash: 'c93f0b7', msg: 'feat(js): async/await state-machine lowering' },
      { hash: 'e50d9aa', msg: 'perf(tab): skip relayout on paint-only style diffs' },
    ];
    for (const { hash, msg } of commits) {
      const li = document.createElement('li');
      const code = document.createElement('code');
      code.textContent = hash;
      li.append(code, ' ' + msg);
      $('#commits').appendChild(li);
    }
    status.textContent = `Loaded ${commits.length} commits in ${Math.round(performance.now())} ms (virtual clock)`;
  } catch (err) {
    status.textContent = 'Failed: ' + err.message;
  } finally {
    state.loading = false;
    btn.disabled = false;
    btn.textContent = 'Fetch commits (virtual 120 ms)';
  }
}

$('#fetch-btn').addEventListener('click', () => { fetchCommits(); });

setInterval(() => {
  $('#clock').textContent = `t = ${Math.round(performance.now())} ms`;
}, 50);

window.addEventListener('load', () => {
  renderCounter('ready');
  renderTodos();
  console.log('phase8-app initialized');
});
