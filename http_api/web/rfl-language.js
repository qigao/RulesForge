// RulesForge RFL & DataBind .schema language definitions for Monaco Editor.
// Covers 100% of docs/dsl.md syntax, comments, rule attributes, LHS patterns,
// temporal/window clauses, RHS actions/control flow, scalar math, and .schema files.

(function (global) {
  'use strict';

  const RFL_KEYWORDS = [
    // Top-level & structure
    'package', 'import', 'schema', 'global', 'declare', 'enum', 'function',
    'query', 'rule', 'when', 'then', 'end',
    // Rule attributes (hyphenated forms handled explicitly in tokenizer)
    'salience', 'extends', 'timer', 'enabled', 'duration',
    // LHS patterns & clauses
    'or', 'not', 'exists', 'forall', 'eval', 'from', 'accumulate', 'collect',
    'unnest', 'over', 'window', 'time', 'length',
    // Word comparison operators
    'contains', 'containsKey', 'matches', 'startsWith', 'endsWith',
    'lengthIs', 'memberOf', 'in', 'has_flag',
    // Temporal operators
    'after', 'before', 'coincides', 'during', 'within', 'of',
    // RHS actions & control flow
    'insert', 'insertLogical', 'update', 'modify', 'retract', 'halt',
    'setFocus', 'call', 'into', 'if', 'else', 'for', 'while',
    'switch', 'case', 'default', 'break', 'continue',
    // Misc keywords
    'binary', 'codec'
  ];

  const RFL_HYPHEN_KEYWORDS = [
    'agenda-group', 'activation-group', 'no-loop',
    'lock-on-active', 'auto-focus', 'entry-point'
  ];

  const RFL_TYPES = [
    'String', 'string', 'int', 'Integer', 'long', 'Long', 'double', 'Double',
    'float', 'Float', 'Number', 'number', 'boolean', 'Boolean', 'bool',
    'List', 'list', 'Set', 'set', 'Map', 'map', 'Object', 'object',
    'UUID', 'uuid', 'uint64', 'uint64_t', 'UInt64', 'bytes', 'Bytes',
    'datetime', 'DateTime', 'date', 'Date', 'time', 'Time',
    'duration', 'Duration', 'decimal', 'Decimal', 'bigint', 'BigInt',
    'money', 'Money'
  ];

  const RFL_CONSTANTS = ['true', 'false', 'nil', 'this', 'pi'];

  const RFL_FUNCTIONS = [
    // Unary scalar functions
    'floor', 'ceil', 'abs', 'round', 'sqrt', 'sin', 'cos', 'tan',
    'acos', 'asin', 'atan', 'log', 'exp',
    // Binary scalar functions
    'min', 'max', 'pow', 'fmod',
    // Accumulate functions
    'sum', 'count', 'avg'
  ];

  const SCHEMA_KEYWORDS = [
    'schema', 'message', 'composite', 'enum', 'optional', 'list', 'map', 'set',
    'id', 'version', 'byte_order', 'little', 'big', 'true', 'false'
  ];

  const SCHEMA_TYPES = [
    'string', 'bool', 'int8', 'int16', 'int32', 'int64',
    'uint8', 'uint16', 'uint32', 'uint64', 'float', 'double',
    'bytes', 'uuid', 'datetime', 'date', 'time', 'duration',
    'decimal', 'bigint', 'money'
  ];

  const HOVER_DOCS = {
    'package': 'Declares the namespace for types, rules, and queries in this RFL file.',
    'import': 'Imports another RFL file (`import pkg.Type` / `import pkg.*`) or a DataBind schema (`import schema "file.schema"`).',
    'schema': 'Used with `import schema "path.schema"` to import external DataBind input types.',
    'global': 'Declares a session-scoped global variable (e.g., `global List results`).',
    'declare': 'Declares an internal derived fact type produced inside the rule session.',
    'enum': 'Defines a fixed set of symbolic enum values usable in constraints and RHS assignments.',
    'rule': 'Defines a production rule with optional attributes, `when` (LHS) patterns, and `then` (RHS) actions.',
    'query': 'Defines a named query over working memory (`query "Name"(Type $param) ... end`).',
    'salience': 'Integer priority for rule conflict resolution (higher fires first).',
    'extends': 'Inherits LHS patterns from a parent rule (`extends "ParentRule"`).',
    'agenda-group': 'Assigns this rule to a named agenda focus group (`setFocus("group")`).',
    'activation-group': 'At most one rule in the same activation-group fires per match cycle.',
    'no-loop': 'Prevents a rule from reactivating itself via its own `update`/`modify` RHS actions.',
    'lock-on-active': 'Prevents reactivation while the rule\'s agenda-group is active.',
    'auto-focus': 'Automatically focuses this rule\'s agenda-group when activated.',
    'timer': 'Delayed/periodic firing: `timer <initial_ms>` or `timer <initial_ms>, <repeat_ms>`.',
    'duration': 'Requires the rule condition to stay true for `<ms>` milliseconds before firing.',
    'accumulate': 'Aggregates matching facts (`sum`, `count`, `avg`, `min`, `max`), optionally with `over window:length(N)` or `over window:time(60s)`.',
    'collect': 'Collects all matching source facts into a collection binding.',
    'unnest': 'Iterates elements of a bound collection field (`from unnest($order.items)`).',
    'entry-point': 'Matches events inserted into a named event stream (`from entry-point "stream"`).',
    'insertLogical': 'Inserts a truth-maintained fact that is automatically retracted when its supporting premise ceases to hold.',
    'call': 'Invokes a statically bound Toad script export (`call "module.fn"($arg) into $result`).',
    'within': 'Temporal window constraint (`within 60s of $event`).',
    'after': 'Temporal constraint requiring LHS timestamp to occur after RHS timestamp.',
    'before': 'Temporal constraint requiring LHS timestamp to occur before RHS timestamp.',
    'coincides': 'Temporal constraint requiring matching timestamps.',
    'during': 'Temporal containment constraint.',
    'has_flag': 'Bitmask flag test operator (`flags has_flag 4`).'
  };

  function registerRulesForgeLanguages(monaco, getSymbols) {
    if (!monaco || !monaco.languages) return;

    // 1. Register RFL language
    monaco.languages.register({
      id: 'rfl',
      extensions: ['.rfl'],
      aliases: ['RulesForge DSL', 'RFL', 'rfl']
    });

    monaco.languages.setLanguageConfiguration('rfl', {
      comments: {
        lineComment: '//',
        blockComment: ['/*', '*/']
      },
      brackets: [
        ['{', '}'],
        ['[', ']'],
        ['(', ')']
      ],
      autoClosingPairs: [
        { open: '{', close: '}' },
        { open: '[', close: ']' },
        { open: '(', close: ')' },
        { open: '"', close: '"', notIn: ['string'] },
        { open: "'", close: "'", notIn: ['string'] }
      ],
      surroundingPairs: [
        { open: '{', close: '}' },
        { open: '[', close: ']' },
        { open: '(', close: ')' },
        { open: '"', close: '"' },
        { open: "'", close: "'" }
      ],
      folding: {
        markers: {
          start: /^\s*(rule|declare|enum|query|function)\b/,
          end: /^\s*end\b/
        }
      },
      wordPattern: /\$?[a-zA-Z_][\w-]*/
    });

    monaco.languages.setMonarchTokensProvider('rfl', {
      defaultToken: '',
      tokenPostfix: '.rfl',
      keywords: RFL_KEYWORDS,
      typeKeywords: RFL_TYPES,
      constants: RFL_CONSTANTS,
      functions: RFL_FUNCTIONS,
      operators: [
        '==', '!=', '>=', '<=', '>', '<',
        '&&', '||', '!', '!.', ':=', '.*',
        '+', '-', '*', '/', '='
      ],
      symbols: /[=><!~?:&|+\-*\/\^%\.]+/,
      escapes: /\\(?:[abfnrtv\\"']|x[0-9A-Fa-f]{1,4}|u[0-9A-Fa-f]{4})/,

      tokenizer: {
        root: [
          // Whitespace
          { include: '@whitespace' },

          // Annotations (@role, @expires, etc.)
          [/@[a-zA-Z_][\w-]*/, 'annotation'],

          // Hyphenated RFL keywords (must precede identifier/minus)
          [/\b(?:agenda-group|activation-group|no-loop|lock-on-active|auto-focus|entry-point)\b/, 'keyword'],

          // Bound variables ($order, $x)
          [/\$[a-zA-Z_]\w*/, 'variable'],

          // Duration literals (60s, 500ms, 5m, 2h)
          [/\b\d+(?:ms|s|m|h)\b/, 'number.duration'],

          // Floating point & integer numbers
          [/\b\d+\.\d+(?:[eE][+-]?\d+)?\b/, 'number.float'],
          [/\b0[xX][0-9a-fA-F]+\b/, 'number.hex'],
          [/\b\d+\b/, 'number'],

          // Strings (double and single quoted)
          [/"([^"\\]|\\.)*$/, 'string.invalid'],
          [/"/, { token: 'string.quote', bracket: '@open', next: '@string_double' }],
          [/'([^'\\]|\\.)*$/, 'string.invalid'],
          [/'/, { token: 'string.quote', bracket: '@open', next: '@string_single' }],

          // Identifiers & keywords
          [/[a-zA-Z_]\w*/, {
            cases: {
              '@keywords': 'keyword',
              '@typeKeywords': 'type',
              '@constants': 'constant.language',
              '@functions': 'predefined',
              '^[A-Z][A-Z0-9_]+$': 'constant',
              '^[A-Z]': 'type.identifier',
              '@default': 'identifier'
            }
          }],

          // Delimiters and operators
          [/[{}()\[\]]/, '@brackets'],
          [/[;,]/, 'delimiter'],
          [/@symbols/, {
            cases: {
              '@operators': 'operator',
              '@default': ''
            }
          }]
        ],

        whitespace: [
          [/[ \t\r\n]+/, 'white'],
          [/\/\*/, 'comment', '@comment'],
          [/\/\/.*$/, 'comment'],
          [/--.*$/, 'comment'],
          [/#.*$/, 'comment']
        ],

        comment: [
          [/[^\/*]+/, 'comment'],
          [/\*\//, 'comment', '@pop'],
          [/[\/*]/, 'comment']
        ],

        string_double: [
          [/[^\\"]+/, 'string'],
          [/@escapes/, 'string.escape'],
          [/\\./, 'string.escape.invalid'],
          [/"/, { token: 'string.quote', bracket: '@close', next: '@pop' }]
        ],

        string_single: [
          [/[^\\']+/, 'string'],
          [/@escapes/, 'string.escape'],
          [/\\./, 'string.escape.invalid'],
          [/'/, { token: 'string.quote', bracket: '@close', next: '@pop' }]
        ]
      }
    });

    // 2. Register DataBind .schema language
    monaco.languages.register({
      id: 'databind-schema',
      extensions: ['.schema'],
      aliases: ['DataBind Schema', 'schema']
    });

    monaco.languages.setLanguageConfiguration('databind-schema', {
      comments: { lineComment: '//', blockComment: ['/*', '*/'] },
      brackets: [['{', '}'], ['[', ']'], ['(', ')']],
      autoClosingPairs: [
        { open: '{', close: '}' },
        { open: '[', close: ']' },
        { open: '(', close: ')' },
        { open: '"', close: '"' }
      ]
    });

    monaco.languages.setMonarchTokensProvider('databind-schema', {
      keywords: SCHEMA_KEYWORDS,
      typeKeywords: SCHEMA_TYPES,
      tokenizer: {
        root: [
          [/[ \t\r\n]+/, 'white'],
          [/\/\/.*$/, 'comment'],
          [/\/\*/, 'comment', '@comment'],
          [/"([^"\\]|\\.)*"/, 'string'],
          [/\b\d+\b/, 'number'],
          [/[a-zA-Z_]\w*/, {
            cases: {
              '@keywords': 'keyword',
              '@typeKeywords': 'type',
              '^[A-Z][A-Z0-9_]+$': 'constant',
              '^[A-Z]': 'type.identifier',
              '@default': 'identifier'
            }
          }],
          [/[{}()\[\]<>]/, '@brackets'],
          [/[;,=]/, 'delimiter']
        ],
        comment: [
          [/[^\/*]+/, 'comment'],
          [/\*\//, 'comment', '@pop'],
          [/[\/*]/, 'comment']
        ]
      }
    });

    // 3. Register custom dark studio theme
    monaco.editor.defineTheme('rulesforge-dark', {
      base: 'vs-dark',
      inherit: true,
      rules: [
        { token: 'keyword', foreground: 'C586C0', fontStyle: 'bold' },
        { token: 'type', foreground: '4EC9B0' },
        { token: 'type.identifier', foreground: '4EC9B0' },
        { token: 'variable', foreground: '9CDCFE' },
        { token: 'predefined', foreground: 'DCDCAA' },
        { token: 'constant', foreground: '4FC1FF' },
        { token: 'constant.language', foreground: '569CD6' },
        { token: 'number.duration', foreground: 'B5CEA8', fontStyle: 'bold' },
        { token: 'annotation', foreground: 'D7BA7D' },
        { token: 'comment', foreground: '6A9955', fontStyle: 'italic' },
        { token: 'string', foreground: 'CE9178' }
      ],
      colors: {
        'editor.background': '#0F141B',
        'editorLineNumber.foreground': '#4E5D70',
        'editorLineNumber.activeForeground': '#CBD5E1',
        'editor.lineHighlightBackground': '#161E29',
        'editor.selectionBackground': '#264F78AA'
      }
    });

    // 4. Hover provider for docs/dsl.md reference
    monaco.languages.registerHoverProvider('rfl', {
      provideHover: function (model, position) {
        const word = model.getWordAtPosition(position);
        if (!word) return null;
        const doc = HOVER_DOCS[word.word];
        if (!doc) return null;
        return {
          range: new monaco.Range(
            position.lineNumber, word.startColumn,
            position.lineNumber, word.endColumn
          ),
          contents: [
            { value: '**`' + word.word + '`**' },
            { value: doc }
          ]
        };
      }
    });

    // 5. Context-aware CompletionItemProvider (static docs/dsl.md + live backend symbols)
    monaco.languages.registerCompletionItemProvider('rfl', {
      triggerCharacters: ['.', '$', '"'],
      provideCompletionItems: function (model, position) {
        const word = model.getWordUntilPosition(position);
        const range = {
          startLineNumber: position.lineNumber,
          endLineNumber: position.lineNumber,
          startColumn: word.startColumn,
          endColumn: word.endColumn
        };

        const linePrefix = model.getLineContent(position.lineNumber).slice(0, position.column - 1);
        const symbols = typeof getSymbols === 'function' ? (getSymbols() || {}) : {};
        const suggestions = [];

        // If typing after `$var.` or `$var!.`, suggest fields from all known declarations
        if (/\$[a-zA-Z_]\w*!?\.\w*$/.test(linePrefix)) {
          const seen = new Set();
          for (const decl of (symbols.declarations || [])) {
            for (const f of (decl.fields || [])) {
              const key = decl.name + '.' + f.name;
              if (seen.has(key)) continue;
              seen.add(key);
              suggestions.push({
                label: f.name,
                kind: monaco.languages.CompletionItemKind.Field,
                detail: `${decl.name}.${f.name}: ${f.type}` + (decl.from_schema ? ' (schema)' : ''),
                insertText: f.name,
                range
              });
            }
          }
          suggestions.push({
            label: 'size',
            kind: monaco.languages.CompletionItemKind.Property,
            detail: 'Collection size (numeric expr)',
            insertText: 'size',
            range
          });
          return { suggestions };
        }

        // Snippets for docs/dsl.md constructs
        const snippets = [
          {
            label: 'rule',
            detail: 'RFL rule block',
            insertText: 'rule "${1:RuleName}"\nsalience ${2:10}\nwhen\n    \\$${3:o}: ${4:FactType}(${5:field > 0})\nthen\n    ${6:halt}\nend'
          },
          {
            label: 'declare',
            detail: 'Internal fact declaration',
            insertText: 'declare ${1:FactName}\n    ${2:id}: ${3:int}\n    ${4:message}: String\nend'
          },
          {
            label: 'enum',
            detail: 'Symbolic enum declaration',
            insertText: 'enum ${1:Status}\n    ${2:PENDING}\n    ${3:CONFIRMED}\nend'
          },
          {
            label: 'import schema',
            detail: 'Import DataBind .schema file',
            insertText: 'import schema "${1:order.schema}"'
          },
          {
            label: 'query',
            detail: 'Named query over working memory',
            insertText: 'query "${1:FindItems}"\n    \\$${2:item}: ${3:FactType}(${4:active == true})\nend'
          },
          {
            label: 'from accumulate (window:time)',
            detail: 'Sliding time-window accumulate pattern',
            insertText: '\\$${1:total}: Number() from accumulate(\n    \\$${2:e}: ${3:Event}() over window:time(${4:60s}),\n    ${5:sum}(\\$${2:e}.${6:amount})\n)'
          },
          {
            label: 'from accumulate (window:length)',
            detail: 'Sliding length-window accumulate pattern',
            insertText: '\\$${1:cnt}: Number() from accumulate(\n    ${2:Event}() over window:length(${3:5}),\n    count()\n)'
          },
          {
            label: 'from collect',
            detail: 'Collect matching facts',
            insertText: '\\$${1:items}: List() from collect(\\$${2:o}: ${3:Order}())'
          },
          {
            label: 'from unnest',
            detail: 'Unnest collection field',
            insertText: '\\$${1:item}: ${2:Item}() from unnest(\\$${3:order}.${4:items})'
          },
          {
            label: 'from entry-point',
            detail: 'Stream entry-point pattern',
            insertText: '\\$${1:e}: ${2:Event}() from entry-point "${3:sensor-stream}"'
          },
          {
            label: 'insert',
            detail: 'RHS insert fact action',
            insertText: 'insert ${1:Alert} { ${2:message} = "${3:triggered}" }'
          },
          {
            label: 'insertLogical',
            detail: 'RHS truth-maintained logical insert',
            insertText: 'insertLogical ${1:Status} { ${2:value} = "${3:active}" }'
          },
          {
            label: 'update',
            detail: 'RHS update bound fact',
            insertText: 'update \\$${1:o} { ${2:field} = ${3:"value"} }'
          },
          {
            label: 'call',
            detail: 'Toad RHS CALL action',
            insertText: 'call "${1:pricing.calculate}"(\\$${2:order}.${3:amount}) into \\$${4:result}'
          },
          {
            label: 'if / else',
            detail: 'RHS conditional block',
            insertText: 'if \\$${1:o}.${2:total} > ${3:1000} {\n    ${4:update \\$o { tier = "VIP" }}\n} else {\n    ${5:update \\$o { tier = "STD" }}\n}'
          },
          {
            label: 'for ... in',
            detail: 'RHS loop over collection',
            insertText: 'for \\$${1:x} in \\$${2:order}.${3:items} {\n    ${4}\n}'
          }
        ];

        for (const s of snippets) {
          suggestions.push({
            label: s.label,
            kind: monaco.languages.CompletionItemKind.Snippet,
            detail: s.detail,
            insertText: s.insertText,
            insertTextRules: monaco.languages.CompletionItemInsertTextRule.InsertAsSnippet,
            range
          });
        }

        // Dynamic backend symbols: declarations, schema types, enums, globals, queries
        for (const decl of (symbols.declarations || [])) {
          suggestions.push({
            label: decl.name,
            kind: monaco.languages.CompletionItemKind.Class,
            detail: decl.from_schema ? `Schema type (${decl.schema_source || '.schema'})` : 'Declared fact type',
            insertText: decl.name,
            range
          });
        }
        for (const en of (symbols.enums || [])) {
          suggestions.push({
            label: en.name,
            kind: monaco.languages.CompletionItemKind.Enum,
            detail: en.from_schema ? 'Schema enum' : 'RFL enum',
            insertText: en.name,
            range
          });
          for (const v of (en.values || [])) {
            suggestions.push({
              label: v,
              kind: monaco.languages.CompletionItemKind.EnumMember,
              detail: `${en.name}.${v}`,
              insertText: v,
              range
            });
          }
        }
        for (const g of (symbols.globals || [])) {
          suggestions.push({
            label: '$' + g.name,
            kind: monaco.languages.CompletionItemKind.Variable,
            detail: `global ${g.type} ${g.name}`,
            insertText: '$' + g.name,
            range
          });
        }

        // Keywords, built-in types & functions
        for (const kw of RFL_KEYWORDS.concat(RFL_HYPHEN_KEYWORDS)) {
          suggestions.push({
            label: kw,
            kind: monaco.languages.CompletionItemKind.Keyword,
            detail: HOVER_DOCS[kw] || 'RFL keyword',
            insertText: kw,
            range
          });
        }
        for (const fn of RFL_FUNCTIONS) {
          suggestions.push({
            label: fn,
            kind: monaco.languages.CompletionItemKind.Function,
            detail: 'Built-in scalar/accumulate function',
            insertText: fn + '($0)',
            insertTextRules: monaco.languages.CompletionItemInsertTextRule.InsertAsSnippet,
            range
          });
        }

        return { suggestions };
      }
    });
  }

  global.RulesForgeLanguage = {
    registerRulesForgeLanguages,
    RFL_KEYWORDS,
    RFL_HYPHEN_KEYWORDS,
    RFL_TYPES,
    RFL_FUNCTIONS
  };
})(window);
