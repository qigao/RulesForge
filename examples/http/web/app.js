// RulesForge Studio frontend controller.
// Pure browser editor: edits RFL, DataBind .schema, and Decision Table .csv files
// while delegating authoritative compilation & semantic validation to RulesForge CHttp API.

(function () {
  'use strict';

  const PRESETS = {
    ecommerce: {
      active: 'rules/pricing.rfl',
      facts: [{ type: 'Order', fields: { id: 1, total: 6000, status: 1, tier: '' } }],
      files: {
        'rules/pricing.rfl': `package com.example.pricing

import schema "../schemas/order.schema"

declare PricingAlert
    orderId: int
    tier: String
    reason: String
end

// RulesForge DSL supports //, --, #, and /* */ comments
rule "VipOrderTiering"
salience 20
no-loop
when
    $o: Order(total >= 1000.0 && status == OrderStatus.PAID)
then
    if $o.total >= 5000.0 {
        update $o { tier = "PLATINUM" }
        insert PricingAlert { orderId = $o.id, tier = "PLATINUM", reason = "High value order" }
    } else {
        update $o { tier = "VIP" }
        insert PricingAlert { orderId = $o.id, tier = "VIP", reason = "VIP threshold reached" }
    }
end

query VipOrders() returns ($o: Order)
    $o: Order(tier in ("VIP", "PLATINUM"))
end
`,
        'schemas/order.schema': `schema Ecommerce [id(1), version(1), byte_order(little)];

enum OrderStatus <uint8> {
    PENDING = 0;
    PAID = 1;
    SHIPPED = 2;
    CANCELLED = 3;
}

message Order {
    int64 id;
    double total;
    OrderStatus status;
    string tier;
}
`
      }
    },

    fraud: {
      active: 'fraud.rfl',
      facts: [{ type: 'PaymentEvent', entry_point: 'payments', event_time_ms: 0,
        fields: { accountId: 'A-1', amount: 2500, timestamp: 0 } }],
      files: {
        'fraud.rfl': `package com.example.fraud

declare PaymentEvent
    accountId: String
    amount: double
    timestamp: long
end

declare FraudAlert
    accountId: String
    totalAmount: double
    eventCount: int
end

rule "RapidSpendSpike"
salience 100
lock-on-active
when
    $e: PaymentEvent(amount > 500.0) from entry-point "payments"
    $sum: Number(doubleValue > 2000.0) from accumulate(
        $p: PaymentEvent(accountId == $e.accountId) over window:time(60s) from entry-point "payments",
        sum($p.amount)
    )
then
    insertLogical FraudAlert {
        accountId = $e.accountId,
        totalAmount = $sum.doubleValue,
        eventCount = 1
    }
end
`
      }
    },

    multifile: {
      active: 'main.rfl',
      facts: [{ type: 'Customer', fields: { id: 1, age: 26, vip: true } }],
      files: {
        'main.rfl': `package com.example.app

import common.*

rule "BaseAdultCheck"
salience 10
when
    $c: Customer(age >= 18)
then
    insert AuditRecord { message = "adult verified" }
end

rule "PremiumAdultCheck"
salience 5
when
    $c: Customer(age >= 18 && vip == true)
then
    insert AuditRecord { message = "vip adult verified" }
end

query FindVipCustomers() returns ($c: Customer)
    $c: Customer(vip == true)
end
`,
        'common/customer.rfl': `declare Customer
    id: int
    age: int
    vip: boolean
end
`,
        'common/audit.rfl': `declare AuditRecord
    message: String
end
`
      }
    },

    decision_table: {
      active: 'offers.csv',
      facts: [{ type: 'Customer', fields: { name: 'Sam', balance: 6000 } }],
      files: {
        'offers.csv': `PACKAGE,com.example.offers
DECLARE,Customer,"name: String, balance: double"
DECLARE,Offer,"message: String"
,CONDITION: Customer(balance > $1),"ACTION: insert Offer { message = ""$1"" }"
Gold Offer,5000,GoldTierApproved
Silver Offer,1000,SilverTierApproved
`
      }
    }
  };

  let state = {
    files: {},
    activeFile: '',
    lastSymbols: null,
    monaco: null,
    editor: null,
    models: {},
    debounceTimer: null,
    requestSeq: 0,
    trialRevision: 0,
    trialPending: false
  };

  const els = {
    healthDot: document.getElementById('healthDot'),
    presetSelect: document.getElementById('presetSelect'),
    verifyKbToggle: document.getElementById('verifyKbToggle'),
    validateBtn: document.getElementById('validateBtn'),
    trialBtn: document.getElementById('trialBtn'),
    trialPane: document.getElementById('trialPane'),
    trialFacts: document.getElementById('trialFacts'),
    trialStatus: document.getElementById('trialStatus'),
    trialOutput: document.getElementById('trialOutput'),
    addRflBtn: document.getElementById('addRflBtn'),
    addSchemaBtn: document.getElementById('addSchemaBtn'),
    addCsvBtn: document.getElementById('addCsvBtn'),
    fileList: document.getElementById('fileList'),
    symbolsPanel: document.getElementById('symbolsPanel'),
    symbolCount: document.getElementById('symbolCount'),
    activeFileName: document.getElementById('activeFileName'),
    activeFileKind: document.getElementById('activeFileKind'),
    validationBadge: document.getElementById('validationBadge'),
    latencyBadge: document.getElementById('latencyBadge'),
    editorContainer: document.getElementById('editorContainer'),
    fallbackEditor: document.getElementById('fallbackEditor'),
    generatedRflPane: document.getElementById('generatedRflPane'),
    generatedRflCode: document.getElementById('generatedRflCode'),
    diagnosticsList: document.getElementById('diagnosticsList'),
    errorCount: document.getElementById('errorCount')
  };

  function fileKind(path) {
    if (path.endsWith('.schema')) return 'schema';
    if (path.endsWith('.csv')) return 'csv';
    return 'rfl';
  }

  function monacoLanguageFor(path) {
    const kind = fileKind(path);
    if (kind === 'schema') return 'databind-schema';
    if (kind === 'csv') return 'plaintext';
    return 'rfl';
  }

  function getFileContent(path) {
    if (state.monaco && state.models[path]) {
      return state.models[path].getValue();
    }
    return state.files[path] || '';
  }

  function setFileContent(path, content) {
    state.files[path] = content;
    if (state.monaco) {
      if (!state.models[path]) {
        const uri = state.monaco.Uri.parse('inmemory://workspace/' + path);
        state.models[path] = state.monaco.editor.createModel(content, monacoLanguageFor(path), uri);
        state.models[path].onDidChangeContent(() => {
          state.files[path] = state.models[path].getValue();
          trialChanged();
          scheduleValidation();
        });
      } else if (state.models[path].getValue() !== content) {
        state.models[path].setValue(content);
      }
    } else if (path === state.activeFile) {
      els.fallbackEditor.value = content;
    }
  }

  function renderFileList() {
    els.fileList.innerHTML = '';
    const paths = Object.keys(state.files).sort();
    for (const path of paths) {
      const kind = fileKind(path);
      const li = document.createElement('li');
      li.className = 'file-item' + (path === state.activeFile ? ' active' : '');
      li.setAttribute('role', 'option');
      li.setAttribute('aria-selected', String(path === state.activeFile));

      const left = document.createElement('div');
      left.className = 'file-item-left';

      const tag = document.createElement('span');
      tag.className = 'file-tag ' + kind;
      tag.textContent = kind.toUpperCase();

      const name = document.createElement('span');
      name.className = 'file-item-name';
      name.textContent = path;
      name.title = path;

      left.appendChild(tag);
      left.appendChild(name);
      li.appendChild(left);

      if (paths.length > 1) {
        const del = document.createElement('button');
        del.className = 'file-delete-btn';
        del.type = 'button';
        del.textContent = '×';
        del.title = 'Remove ' + path;
        del.addEventListener('click', (ev) => {
          ev.stopPropagation();
          deleteFile(path);
        });
        li.appendChild(del);
      }

      li.addEventListener('click', () => selectFile(path));
      els.fileList.appendChild(li);
    }
  }

  function selectFile(path, line, column) {
    if (!(path in state.files)) return;
    if (state.activeFile !== path) trialChanged();
    state.activeFile = path;
    const kind = fileKind(path);
    els.activeFileName.textContent = path;
    els.activeFileKind.textContent = kind.toUpperCase();
    els.activeFileKind.className = 'file-tag ' + kind;

    if (state.editor && state.models[path]) {
      state.editor.setModel(state.models[path]);
      if (line && line > 0) {
        state.editor.revealLineInCenter(line);
        state.editor.setPosition({ lineNumber: line, column: column && column > 0 ? column : 1 });
        state.editor.focus();
      }
    } else {
      els.fallbackEditor.value = state.files[path];
    }

    renderFileList();
    scheduleValidation(100);
  }

  function addFile(ext, defaultTemplate) {
    const raw = window.prompt(`New ${ext} file path (e.g. common/types${ext}):`, `untitled${ext}`);
    if (!raw) return;
    let path = raw.trim().replace(/\\/g, '/').replace(/^\/+/, '');
    if (!path) return;
    if (!path.endsWith(ext)) path += ext;
    if (path in state.files) {
      selectFile(path);
      return;
    }
    setFileContent(path, defaultTemplate);
    selectFile(path);
  }

  function deleteFile(path) {
    if (Object.keys(state.files).length <= 1) return;
    trialChanged();
    delete state.files[path];
    if (state.models[path]) {
      state.models[path].dispose();
      delete state.models[path];
    }
    if (state.activeFile === path) {
      state.activeFile = Object.keys(state.files).sort()[0];
      selectFile(state.activeFile);
    } else {
      renderFileList();
      scheduleValidation();
    }
  }

  function loadPreset(presetKey) {
    const preset = PRESETS[presetKey] || PRESETS.ecommerce;
    for (const path of Object.keys(state.models)) {
      state.models[path].dispose();
    }
    state.models = {};
    state.files = {};
    for (const [path, content] of Object.entries(preset.files)) {
      setFileContent(path, content);
    }
    state.activeFile = preset.active;
    selectFile(state.activeFile);
    els.trialFacts.value = JSON.stringify(preset.facts, null, 2);
    els.trialFacts.removeAttribute('aria-invalid');
    trialChanged();
  }

  function pickPrimaryTarget() {
    const activeKind = fileKind(state.activeFile);
    if (activeKind === 'rfl' || activeKind === 'csv') {
      return { path: state.activeFile, kind: activeKind };
    }
    // Editing a .schema file: validate the first .rfl or .csv file in the workspace
    const paths = Object.keys(state.files).sort();
    const firstRfl = paths.find((p) => fileKind(p) === 'rfl');
    if (firstRfl) return { path: firstRfl, kind: 'rfl' };
    const firstCsv = paths.find((p) => fileKind(p) === 'csv');
    if (firstCsv) return { path: firstCsv, kind: 'csv' };
    return null;
  }

  function clearAllMarkers() {
    if (!state.monaco) return;
    for (const model of Object.values(state.models)) {
      state.monaco.editor.setModelMarkers(model, 'rulesforge', []);
    }
  }

  function applyMarkers(errors, fallbackPath) {
    if (!state.monaco) return;
    clearAllMarkers();
    const byFile = {};
    for (const err of (errors || [])) {
      const target = (err.file && state.models[err.file]) ? err.file : fallbackPath;
      if (!target || !state.models[target]) continue;
      if (!byFile[target]) byFile[target] = [];
      const line = err.line && err.line > 0 ? err.line : 1;
      const col = err.column && err.column > 0 ? err.column : 1;
      byFile[target].push({
        severity: state.monaco.MarkerSeverity.Error,
        startLineNumber: line,
        startColumn: col,
        endLineNumber: line,
        endColumn: col + 12,
        message: err.message || 'Validation error'
      });
    }
    for (const [path, markers] of Object.entries(byFile)) {
      state.monaco.editor.setModelMarkers(state.models[path], 'rulesforge', markers);
    }
  }

  function renderDiagnostics(errors, fallbackPath) {
    const list = errors || [];
    els.errorCount.textContent = String(list.length);
    els.diagnosticsList.innerHTML = '';

    if (list.length === 0) {
      const empty = document.createElement('div');
      empty.className = 'empty-state';
      empty.textContent = 'Validation passed with 0 errors.';
      els.diagnosticsList.appendChild(empty);
      return;
    }

    for (const err of list) {
      const item = document.createElement('div');
      item.className = 'diag-item';

      const loc = document.createElement('span');
      loc.className = 'diag-loc';
      const file = err.file || fallbackPath || '<input>';
      loc.textContent = err.line > 0 ? `${file}:${err.line}:${err.column || 1}` : file;

      const msg = document.createElement('span');
      msg.className = 'diag-msg';
      msg.textContent = err.message || 'Error';

      item.appendChild(loc);
      item.appendChild(msg);
      item.addEventListener('click', () => {
        if (file in state.files) {
          selectFile(file, err.line || 1, err.column || 1);
        }
      });
      els.diagnosticsList.appendChild(item);
    }
  }

  function renderSymbols(data) {
    state.lastSymbols = data;
    els.symbolsPanel.innerHTML = '';
    if (!data) {
      els.symbolCount.textContent = '0';
      return;
    }

    const decls = data.declarations || [];
    const enums = data.enums || [];
    const globals = data.globals || [];
    const rules = data.rules || [];
    const queries = data.queries || [];
    const total = decls.length + enums.length + globals.length + rules.length + queries.length;
    els.symbolCount.textContent = String(total);

    function addGroup(title, items, renderItem) {
      if (items.length === 0) return;
      const h = document.createElement('div');
      h.className = 'symbol-group-title';
      h.textContent = `${title} (${items.length})`;
      els.symbolsPanel.appendChild(h);
      for (const it of items) {
        renderItem(it);
      }
    }

    addGroup('Types & Schemas', decls, (d) => {
      const row = document.createElement('div');
      row.className = 'symbol-row';
      row.innerHTML = `<span>${escapeHtml(d.name)}</span>` +
        (d.from_schema ? '<span class="file-tag schema">SCHEMA</span>' : '<span class="file-tag">RFL</span>');
      els.symbolsPanel.appendChild(row);
      if (d.fields && d.fields.length) {
        const fields = document.createElement('div');
        fields.className = 'symbol-fields';
        fields.textContent = d.fields.map((f) => `${f.name}: ${f.type}`).join(', ');
        els.symbolsPanel.appendChild(fields);
      }
    });

    addGroup('Enums', enums, (e) => {
      const row = document.createElement('div');
      row.className = 'symbol-row';
      row.innerHTML = `<span>${escapeHtml(e.name)}</span>` +
        (e.from_schema ? '<span class="file-tag schema">SCHEMA</span>' : '<span class="file-tag">ENUM</span>');
      els.symbolsPanel.appendChild(row);
      if (e.values && e.values.length) {
        const vals = document.createElement('div');
        vals.className = 'symbol-fields';
        vals.textContent = e.values.join(' | ');
        els.symbolsPanel.appendChild(vals);
      }
    });

    addGroup('Rules', rules, (r) => {
      const row = document.createElement('div');
      row.className = 'symbol-row';
      row.innerHTML = `<span>${escapeHtml(r.name)}</span><span class="badge">s:${r.salience}</span>`;
      els.symbolsPanel.appendChild(row);
    });

    addGroup('Queries', queries, (q) => {
      const row = document.createElement('div');
      row.className = 'symbol-row';
      row.innerHTML = `<span>${escapeHtml(q.name)}</span><span class="badge">(${q.parameter_count})</span>`;
      els.symbolsPanel.appendChild(row);
    });

    addGroup('Globals', globals, (g) => {
      const row = document.createElement('div');
      row.className = 'symbol-row';
      row.innerHTML = `<span>$${escapeHtml(g.name)}</span><span class="badge">${escapeHtml(g.type)}</span>`;
      els.symbolsPanel.appendChild(row);
    });
  }

  function escapeHtml(text) {
    return String(text || '')
      .replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;');
  }

  function scheduleValidation(delayMs = 250) {
    if (state.debounceTimer) clearTimeout(state.debounceTimer);
    state.debounceTimer = setTimeout(runValidation, delayMs);
  }

  function workspacePayload(target) {
    const rfl_files = Object.create(null);
    const schemas = Object.create(null);
    for (const path of Object.keys(state.files)) {
      const content = getFileContent(path);
      if (fileKind(path) === 'schema') {
        schemas[path] = content;
      } else if (fileKind(path) === 'rfl' && path !== target.path) {
        rfl_files[path] = content;
      }
    }
    return {
      [target.kind === 'csv' ? 'csv' : 'source']: getFileContent(target.path),
      source_name: target.path,
      rfl_files,
      schemas
    };
  }

  function trialChanged() {
    ++state.trialRevision;
    els.trialOutput.textContent = '';
    els.trialOutput.hidden = true;
    if (els.trialStatus.textContent) els.trialStatus.textContent = 'Draft changed. Try it again.';
  }

  async function runTrial() {
    if (state.trialPending) return;
    els.trialPane.open = true;
    els.trialPane.scrollIntoView({ block: 'nearest' });
    els.trialOutput.hidden = true;
    els.trialOutput.textContent = '';
    const target = pickPrimaryTarget();
    if (!target) {
      els.trialStatus.textContent = 'Add an RFL or CSV file to try.';
      return;
    }

    const factsText = els.trialFacts.value;
    try {
      if (!Array.isArray(JSON.parse(factsText))) throw new Error('Expected an array.');
      els.trialFacts.removeAttribute('aria-invalid');
    } catch (err) {
      els.trialFacts.setAttribute('aria-invalid', 'true');
      els.trialStatus.textContent = `Test facts must be a JSON array. ${err.message}`;
      els.trialFacts.focus();
      return;
    }

    const revision = state.trialRevision;
    state.trialPending = true;
    els.trialBtn.setAttribute('aria-disabled', 'true');
    els.trialStatus.textContent = `Running ${target.path}…`;
    try {
      const workspace = JSON.stringify(workspacePayload(target));
      // Keep exact integer tokens from the facts editor when sending 64-bit fields.
      const resp = await fetch('/api/v1/rules/try', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: `${workspace.slice(0, -1)},"facts":${factsText}}`
      });
      const text = await resp.text();
      if (revision !== state.trialRevision) return;
      const data = JSON.parse(text);
      if (resp.ok) {
        els.trialStatus.textContent = `${target.path} · ${data.fired} rule${data.fired === 1 ? '' : 's'} fired · ${data.facts.length} facts`;
        els.trialOutput.textContent = text;
      } else {
        els.trialStatus.textContent = `Trial failed for ${target.path}.`;
        els.trialOutput.textContent = Array.isArray(data.errors)
          ? data.errors.map((err) => `${err.file || target.path}:${err.line || 0}:${err.column || 0}  ${err.message}`).join('\n')
          : data.error || `HTTP ${resp.status}`;
      }
      els.trialOutput.hidden = false;
    } catch (err) {
      if (revision === state.trialRevision) {
        els.trialStatus.textContent = `Trial request failed. ${err.message}`;
      }
    } finally {
      state.trialPending = false;
      els.trialBtn.removeAttribute('aria-disabled');
    }
  }

  async function runValidation() {
    const target = pickPrimaryTarget();
    if (!target) {
      els.validationBadge.textContent = 'No .rfl/.csv target';
      els.validationBadge.className = 'status-pill status-idle';
      return;
    }

    const seq = ++state.requestSeq;
    const endpoint = target.kind === 'csv'
      ? '/api/v1/decision-table/validate'
      : '/api/v1/rfl/validate';

    const payload = { ...workspacePayload(target), verify_knowledge_base: els.verifyKbToggle.checked };

    const started = performance.now();
    try {
      const resp = await fetch(endpoint, {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      const elapsed = Math.round(performance.now() - started);
      if (seq !== state.requestSeq) return;

      const data = await resp.json();
      els.latencyBadge.textContent = `${elapsed} ms`;
      els.healthDot.className = 'brand-dot online';

      if (data.ok) {
        els.validationBadge.textContent = 'Valid';
        els.validationBadge.className = 'status-pill status-ok';
      } else {
        const count = (data.errors || []).length;
        els.validationBadge.textContent = `${count} Error${count === 1 ? '' : 's'}`;
        els.validationBadge.className = 'status-pill status-err';
      }

      if (target.kind === 'csv' && data.generated_rfl) {
        els.generatedRflPane.classList.remove('hidden');
        els.generatedRflCode.textContent = data.generated_rfl;
      } else {
        els.generatedRflPane.classList.add('hidden');
      }

      applyMarkers(data.errors, target.path);
      renderDiagnostics(data.errors, target.path);
      renderSymbols(data);
    } catch (err) {
      if (seq !== state.requestSeq) return;
      els.healthDot.className = 'brand-dot offline';
      els.validationBadge.textContent = 'Backend Offline';
      els.validationBadge.className = 'status-pill status-err';
      renderDiagnostics([{ file: '<network>', line: 0, column: 0, message: String(err) }], target.path);
    }
  }

  async function checkHealth() {
    try {
      const resp = await fetch('/api/v1/health');
      els.healthDot.className = resp.ok ? 'brand-dot online' : 'brand-dot offline';
    } catch (_) {
      els.healthDot.className = 'brand-dot offline';
    }
  }

  function initFallbackEditor() {
    els.fallbackEditor.addEventListener('input', () => {
      if (!state.activeFile) return;
      state.files[state.activeFile] = els.fallbackEditor.value;
      trialChanged();
      scheduleValidation();
    });
  }

  function tryInitMonaco() {
    if (typeof window.require !== 'function') {
      return;
    }
    window.require.config({
      paths: { vs: 'https://cdn.jsdelivr.net/npm/monaco-editor@0.52.2/min/vs' }
    });
    window.require(['vs/editor/editor.main'], function (monaco) {
      state.monaco = monaco;
      if (window.RulesForgeLanguage) {
        window.RulesForgeLanguage.registerRulesForgeLanguages(monaco, () => state.lastSymbols);
      }

      els.fallbackEditor.style.display = 'none';
      state.editor = monaco.editor.create(els.editorContainer, {
        theme: 'rulesforge-dark',
        automaticLayout: true,
        fontSize: 13.5,
        fontFamily: '"JetBrains Mono", "Cascadia Code", Consolas, monospace',
        minimap: { enabled: false },
        scrollBeyondLastLine: false,
        tabSize: 4,
        insertSpaces: true,
        renderWhitespace: 'selection'
      });

      state.editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyCode.Enter, () => {
        runValidation();
      });
      state.editor.addCommand(monaco.KeyMod.CtrlCmd | monaco.KeyMod.Shift | monaco.KeyCode.Enter, () => {
        runTrial();
      });

      for (const [path, content] of Object.entries(state.files)) {
        setFileContent(path, content);
      }
      selectFile(state.activeFile);
    });
  }

  // Wire UI events
  els.presetSelect.addEventListener('change', () => loadPreset(els.presetSelect.value));
  els.verifyKbToggle.addEventListener('change', () => runValidation());
  els.validateBtn.addEventListener('click', () => runValidation());
  els.trialBtn.addEventListener('click', () => runTrial());
  els.trialFacts.addEventListener('input', () => {
    els.trialFacts.removeAttribute('aria-invalid');
    trialChanged();
  });
  els.addRflBtn.addEventListener('click', () => addFile('.rfl', 'declare NewFact\n    id: int\nend\n'));
  els.addSchemaBtn.addEventListener('click', () =>
    addFile('.schema', 'schema NewSchema [id(2), version(1), byte_order(little)];\n\nmessage Record {\n    int64 id;\n    string name;\n}\n')
  );
  els.addCsvBtn.addEventListener('click', () =>
    addFile('.csv', 'PACKAGE,com.example.dt\nDECLARE,Item,"value: int"\nDECLARE,Alert,"msg: String"\n,CONDITION: Item(value > $1),"ACTION: insert Alert { msg = ""$1"" }"\nRule1,10,Triggered\n')
  );

  window.addEventListener('keydown', (ev) => {
    if (!ev.defaultPrevented && !ev.repeat && (ev.ctrlKey || ev.metaKey) && ev.key === 'Enter') {
      ev.preventDefault();
      if (ev.shiftKey) runTrial();
      else runValidation();
    }
  });

  initFallbackEditor();
  loadPreset('ecommerce');
  checkHealth();

  // Wait briefly for async Monaco AMD loader script; fallback textarea works immediately offline
  const monacoWait = setInterval(() => {
    if (typeof window.require === 'function') {
      clearInterval(monacoWait);
      tryInitMonaco();
    }
  }, 80);
  setTimeout(() => clearInterval(monacoWait), 6000);
})();
