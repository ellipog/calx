// What VS Code shows from the language server, `calx lsp`: errors, hovers, completion and the rest.
// A compiler from before it had one says so by stopping at once, and extension.js then checks and
// formats files with `calx check` and `calx fmt` instead.
'use strict';

const vscode = require('vscode');
const { Client } = require('./client');

// A server that keeps stopping isn't started again: this many times in this long.
const MOST_RESTARTS = 4;
const RESTART_WINDOW_MS = 3 * 60 * 1000;
const CONTENT_MODIFIED = -32801;
const REQUEST_CANCELLED = -32800;

const SEVERITY = [undefined, vscode.DiagnosticSeverity.Error, vscode.DiagnosticSeverity.Warning, vscode.DiagnosticSeverity.Information];
const LEGEND = new vscode.SemanticTokensLegend(
    ['namespace', 'type', 'enum', 'interface', 'struct', 'typeParameter', 'parameter', 'variable', 'property', 'enumMember',
        'function', 'method'],
    ['declaration', 'readonly', 'defaultLibrary'],
);

const position = (p) => new vscode.Position(p.line, p.character);
const range = (r) => new vscode.Range(position(r.start), position(r.end));
const location = (l) => new vscode.Location(vscode.Uri.parse(l.uri), range(l.range));
const markdown = (m) => new vscode.MarkdownString(m.value);
const plain = (p) => ({ line: p.line, character: p.character });
const plainRange = (r) => ({ start: plain(r.start), end: plain(r.end) });

function workspaceEdit(e) {
    const out = new vscode.WorkspaceEdit();
    for (const [uri, edits] of Object.entries(e.changes ?? {})) {
        for (const x of edits) out.replace(vscode.Uri.parse(uri), range(x.range), x.newText);
    }
    return out;
}

class Server {
    // `compilerFor(doc)` finds a file's compiler, `onMissing(doc)` is told of each open file whose
    // compiler has no server, and `setting(doc, name)` reads one of the extension's settings.
    constructor({ compilerFor, onMissing, setting }) {
        Object.assign(this, { compilerFor, onMissing, setting });
        this.diagnostics = vscode.languages.createDiagnosticCollection('calx');
        this.clients = new Map();   // compiler to its running server
        this.missing = new Set();   // the compilers without one
        this.restarts = new Map();  // compiler to when its server was started again
        this.files = new Map();     // document URI to the compiler whose server has it open
        this.held = new Map();      // document URI to errors not shown until it's saved
    }

    // Whether the file's compiler has a server, which is so until it's found not to.
    has(doc) {
        return this.setting(doc, 'languageServer') !== false && !this.missing.has(this.files.get(doc.uri.toString()) ?? this.compilerFor(doc));
    }

    open(doc) {
        const uri = doc.uri.toString();
        if (doc.languageId !== 'calx' || this.files.has(uri)) return;
        const compiler = this.compilerFor(doc);
        if (this.missing.has(compiler) || this.setting(doc, 'languageServer') === false) {
            this.onMissing(doc);
            return;
        }
        this.files.set(uri, compiler);
        this.client(compiler).notify('textDocument/didOpen', {
            textDocument: { uri, languageId: 'calx', version: doc.version, text: doc.getText() },
        });
    }

    client(compiler) {
        let client = this.clients.get(compiler);
        if (client) return client;
        client = new Client(compiler, {
            folders: (vscode.workspace.workspaceFolders ?? []).map((f) => ({ uri: f.uri.toString(), name: f.name })),
            onNotification: (method, params) => this.heard(method, params),
            onExit: (started) => this.gone(compiler, client, started),
        });
        this.clients.set(compiler, client);
        return client;
    }

    // The server stopped by itself: starts it again with the files it had, unless it can't run.
    gone(compiler, client, started) {
        if (this.clients.get(compiler) !== client) return;
        this.clients.delete(compiler);
        const now = Date.now();
        const recent = (this.restarts.get(compiler) ?? []).filter((t) => now - t < RESTART_WINDOW_MS);
        this.restarts.set(compiler, [...recent, now]);
        if (!started || recent.length >= MOST_RESTARTS) {
            this.missing.add(compiler);
            if (started) {
                vscode.window.showWarningMessage('Calx: the language server keeps stopping, so only errors and formatting are left. '
                    + 'Run "Calx: Restart Language Server" to try it again.');
            }
        }
        const uris = [...this.files].filter(([, c]) => c === compiler).map(([uri]) => uri);
        for (const uri of uris) this.files.delete(uri);
        for (const doc of vscode.workspace.textDocuments) {
            if (uris.includes(doc.uri.toString())) this.open(doc);
        }
    }

    change(e) {
        const uri = e.document.uri.toString();
        if (!this.files.has(uri) || e.contentChanges.length === 0) return;
        this.tell(uri, 'textDocument/didChange', {
            textDocument: { uri, version: e.document.version },
            contentChanges: e.contentChanges.map((c) => ({ range: plainRange(c.range), text: c.text })),
        });
    }

    save(doc) {
        const uri = doc.uri.toString();
        if (this.held.has(uri)) this.show(doc, this.held.get(uri));
        this.tell(uri, 'textDocument/didSave', { textDocument: { uri } });
    }

    close(doc) {
        const uri = doc.uri.toString();
        this.tell(uri, 'textDocument/didClose', { textDocument: { uri } });
        this.files.delete(uri);
        this.held.delete(uri);
        this.diagnostics.delete(doc.uri);
    }

    tell(uri, method, params) {
        this.clients.get(this.files.get(uri))?.notify(method, params);
    }

    // A file changed on the disk, came (1), or went (3).
    changed(uri, type) {
        for (const client of this.clients.values()) {
            client.notify('workspace/didChangeWatchedFiles', { changes: [{ uri: uri.toString(), type }] });
        }
    }

    heard(method, params) {
        if (method === 'window/showMessage') {
            vscode.window.showInformationMessage(`Calx: ${params.message}`);
            return;
        }
        if (method !== 'textDocument/publishDiagnostics') return;
        const doc = vscode.workspace.textDocuments.find((d) => d.uri.toString() === params.uri);
        if (!doc || (params.version !== undefined && params.version !== doc.version)) return;
        if (doc.isDirty && !this.setting(doc, 'checkOnType')) this.held.set(params.uri, params);
        else this.show(doc, params);
    }

    show(doc, params) {
        this.held.delete(doc.uri.toString());
        this.diagnostics.set(doc.uri, params.diagnostics.map((d) => {
            const out = new vscode.Diagnostic(range(d.range), d.message, SEVERITY[d.severity]);
            out.source = 'calx';
            out.tags = d.tags;
            out.relatedInformation = d.relatedInformation?.map((r) => new vscode.DiagnosticRelatedInformation(location(r.location), r.message));
            return out;
        }));
    }

    async ask(doc, method, params, token) {
        const uri = doc.uri.toString();
        const client = this.clients.get(this.files.get(uri));
        if (!client) return null;
        try {
            return await client.request(`textDocument/${method}`, { textDocument: { uri }, ...params }, token);
        } catch (err) {
            // VS Code keeps what it has when it's told so, and asks again after the next change.
            if (err.code === CONTENT_MODIFIED || err.code === REQUEST_CANCELLED) throw new vscode.CancellationError();
            if (err.code === undefined) return null;  // it stopped, and is being started again
            throw err;
        }
    }

    restart() {
        const files = [...this.files.keys()];
        for (const client of this.clients.values()) client.stop();
        this.clients.clear();
        this.missing.clear();
        this.restarts.clear();
        this.files.clear();
        this.diagnostics.clear();
        for (const doc of vscode.workspace.textDocuments) {
            if (doc.languageId === 'calx' || files.includes(doc.uri.toString())) this.open(doc);
        }
    }

    dispose() {
        for (const client of this.clients.values()) client.stop();
        this.clients.clear();
        this.diagnostics.dispose();
    }

    // Everything VS Code can ask for. Each gives nothing for a file without a server.
    register() {
        const at = (doc, method, p, token, more) => this.ask(doc, method, { position: plain(p), ...more }, token);
        const L = vscode.languages;
        const symbol = (s) => {
            // The protocol counts kinds from 1, and VS Code from 0.
            const out = new vscode.DocumentSymbol(s.name, s.detail ?? '', s.kind - 1, range(s.range), range(s.selectionRange));
            out.children = (s.children ?? []).map(symbol);
            return out;
        };
        const watcher = vscode.workspace.createFileSystemWatcher('**/{*.calx,calx.toml}');
        watcher.onDidCreate((uri) => this.changed(uri, 1));
        watcher.onDidChange((uri) => this.changed(uri, 2));
        watcher.onDidDelete((uri) => this.changed(uri, 3));
        return [
            watcher,
            L.registerHoverProvider('calx', {
                provideHover: async (doc, p, token) => {
                    const h = await at(doc, 'hover', p, token);
                    return h && new vscode.Hover(markdown(h.contents), range(h.range));
                },
            }),
            L.registerDefinitionProvider('calx', {
                provideDefinition: async (doc, p, token) => {
                    const l = await at(doc, 'definition', p, token);
                    return l && location(l);
                },
            }),
            L.registerReferenceProvider('calx', {
                provideReferences: async (doc, p, context, token) =>
                    (await at(doc, 'references', p, token, { context }))?.map(location),
            }),
            L.registerDocumentHighlightProvider('calx', {
                provideDocumentHighlights: async (doc, p, token) =>
                    (await at(doc, 'documentHighlight', p, token))?.map((h) => new vscode.DocumentHighlight(range(h.range))),
            }),
            L.registerRenameProvider('calx', {
                prepareRename: async (doc, p, token) => {
                    const r = await at(doc, 'prepareRename', p, token);
                    return r && { range: range(r.range), placeholder: r.placeholder };
                },
                provideRenameEdits: async (doc, p, newName, token) => {
                    const e = await at(doc, 'rename', p, token, { newName });
                    return e && workspaceEdit(e);
                },
            }),
            L.registerDocumentSymbolProvider('calx', {
                provideDocumentSymbols: async (doc, token) => (await this.ask(doc, 'documentSymbol', {}, token))?.map(symbol),
            }),
            L.registerWorkspaceSymbolProvider({
                provideWorkspaceSymbols: async (query, token) => {
                    const [client] = this.clients.values();
                    const found = await client?.request('workspace/symbol', { query }, token).catch(() => null);
                    return found?.map((s) => new vscode.SymbolInformation(s.name, s.kind - 1, '', location(s.location)));
                },
            }),
            L.registerCompletionItemProvider('calx', {
                provideCompletionItems: async (doc, p, token, context) => {
                    const items = await at(doc, 'completion', p, token, { context: { triggerCharacter: context.triggerCharacter } });
                    return items?.map(completion);
                },
            }, '.', '{', ',', ' '),
            L.registerSignatureHelpProvider('calx', {
                provideSignatureHelp: async (doc, p, token) => {
                    const s = await at(doc, 'signatureHelp', p, token);
                    if (!s) return null;
                    const out = new vscode.SignatureHelp();
                    out.signatures = s.signatures.map((x) => {
                        const one = new vscode.SignatureInformation(x.label, x.documentation && markdown(x.documentation));
                        one.parameters = x.parameters.map((y) => new vscode.ParameterInformation(y.label));
                        return one;
                    });
                    out.activeSignature = s.activeSignature;
                    out.activeParameter = s.activeParameter;
                    return out;
                },
            }, '(', ','),
            L.registerDocumentSemanticTokensProvider('calx', {
                provideDocumentSemanticTokens: async (doc, token) => {
                    const t = await this.ask(doc, 'semanticTokens/full', {}, token);
                    return t && new vscode.SemanticTokens(new Uint32Array(t.data));
                },
            }, LEGEND),
            L.registerInlayHintsProvider('calx', {
                provideInlayHints: async (doc, r, token) =>
                    (await this.ask(doc, 'inlayHint', { range: plainRange(r) }, token))
                        ?.map((h) => new vscode.InlayHint(position(h.position), h.label, vscode.InlayHintKind.Type)),
            }),
            L.registerCodeActionsProvider('calx', {
                provideCodeActions: async (doc, r, context, token) => {
                    if (context.diagnostics.length === 0) return null;
                    const found = await this.ask(doc, 'codeAction', { range: plainRange(r), context: { diagnostics: [] } }, token);
                    return found?.map((a) => {
                        const out = new vscode.CodeAction(a.title, vscode.CodeActionKind.QuickFix);
                        out.edit = workspaceEdit(a.edit);
                        // The ones VS Code has, so it knows which each mends.
                        out.diagnostics = context.diagnostics.filter((d) => a.diagnostics.some((x) => x.message === d.message));
                        out.isPreferred = found.length === 1;
                        return out;
                    });
                },
            }, { providedCodeActionKinds: [vscode.CodeActionKind.QuickFix] }),
        ];
    }
}

function completion(c) {
    const label = c.labelDetails ? { label: c.label, description: c.labelDetails.description } : c.label;
    const out = new vscode.CompletionItem(label, c.kind - 1);
    out.detail = c.detail;
    out.documentation = c.documentation && markdown(c.documentation);
    out.sortText = c.sortText;
    out.filterText = c.label;
    out.range = range(c.textEdit.range);
    const snippet = c.insertTextFormat === 2;
    out.insertText = snippet ? new vscode.SnippetString(c.textEdit.newText) : c.textEdit.newText;
    out.additionalTextEdits = c.additionalTextEdits?.map((e) => vscode.TextEdit.replace(range(e.range), e.newText));
    // The cursor is in the call's brackets, where what it takes is worth seeing.
    if (snippet) out.command = { command: 'editor.action.triggerParameterHints', title: 'Show Parameters' };
    // `import std.` and `import std.fs.{` go on to what's inside.
    if (c.label === '{}') {
        out.insertText = new vscode.SnippetString('{$0}');
        out.command = { command: 'editor.action.triggerSuggest', title: 'Show Suggestions' };
    }
    return out;
}

module.exports = { Server };
