// Runs `calx lsp` and talks to it: JSON messages over its standard input and output, as the
// Language Server Protocol frames them. Nothing here needs VS Code, so test/run.mjs can use it.
'use strict';

const childProcess = require('child_process');

// Splits what a server writes into messages: call it with each chunk, and it calls `onMessage`.
function messageReader(onMessage) {
    let chunks = Buffer.alloc(0);
    return (chunk) => {
        chunks = Buffer.concat([chunks, chunk]);
        for (;;) {
            const head = chunks.indexOf('\r\n\r\n');
            if (head < 0) return;
            const length = /content-length:\s*(\d+)/i.exec(chunks.toString('latin1', 0, head));
            if (!length) throw new Error('a message without its length');
            const end = head + 4 + Number(length[1]);
            if (chunks.length < end) return;
            const body = chunks.toString('utf8', head + 4, end);
            chunks = chunks.subarray(end);
            onMessage(JSON.parse(body));
        }
    };
}

function frame(message) {
    const body = Buffer.from(JSON.stringify(message), 'utf8');
    return Buffer.concat([Buffer.from(`Content-Length: ${body.length}\r\n\r\n`, 'latin1'), body]);
}

// What a request's promise fails with when the server says why it can't be done.
class ServerError extends Error {
    constructor(error) {
        super(error.message);
        this.code = error.code;
    }
}

class Client {
    // `onNotification(method, params)` gets what the server says unasked, and `onExit(started)`
    // is called once if it stops by itself: `started` is whether it ever answered.
    constructor(compiler, { folders = [], onNotification = () => {}, onExit = () => {} } = {}) {
        this.compiler = compiler;
        this.waiting = new Map();
        this.next = 1;
        this.stopped = false;
        this.started = false;
        this.stderr = '';
        const gone = () => {
            if (this.stopped) return;
            this.stopped = true;
            for (const { reject } of this.waiting.values()) reject(new Error('the Calx language server stopped'));
            this.waiting.clear();
            onExit(this.started);
        };
        try {
            this.child = childProcess.spawn(compiler, ['lsp'], { windowsHide: true });
        } catch {
            // What isn't a program, such as a `.cmd` on Windows, is refused here and not by an event.
            this.child = null;
            this.ready = Promise.reject(new Error('the Calx language server stopped'));
            this.ready.catch(() => {});
            process.nextTick(gone);
            return;
        }
        this.child.on('error', gone);
        this.child.on('close', gone);
        this.child.stdin.on('error', () => {});
        this.child.stderr.setEncoding('utf8');
        this.child.stderr.on('data', (s) => { this.stderr = (this.stderr + s).slice(-4000); });
        const read = messageReader((m) => {
            if (m.method) {
                // The only things it asks of an editor are ones that need no answer but this.
                if (m.id !== undefined) this.write({ id: m.id, result: null });
                else onNotification(m.method, m.params);
                return;
            }
            const asked = this.waiting.get(m.id);
            this.waiting.delete(m.id);
            if (m.error) asked?.reject(new ServerError(m.error));
            else asked?.resolve(m.result);
        });
        this.child.stdout.on('data', (chunk) => {
            try {
                read(chunk);
            } catch {
                this.child.kill();  // it isn't speaking the protocol, so nothing after this would make sense
            }
        });
        this.ready = this.request('initialize', {
            processId: process.pid,
            rootUri: folders[0]?.uri ?? null,
            workspaceFolders: folders,
            capabilities: { textDocument: { completion: { completionItem: { snippetSupport: true } } } },
        }).then(() => {
            this.started = true;
            this.notify('initialized', {});
        });
        this.ready.catch(() => {});
    }

    write(message) {
        if (!this.stopped && this.child) this.child.stdin.write(frame({ jsonrpc: '2.0', ...message }));
    }

    notify(method, params) {
        this.write({ method, params });
    }

    // `token` is VS Code's: once it's cancelled the server is told to leave the request.
    request(method, params, token) {
        if (this.stopped) return Promise.reject(new Error('the Calx language server stopped'));
        const id = this.next++;
        return new Promise((resolve, reject) => {
            this.waiting.set(id, { resolve, reject });
            this.write({ id, method, params });
            token?.onCancellationRequested(() => {
                if (this.waiting.has(id)) this.notify('$/cancelRequest', { id });
            });
        });
    }

    // Asks it to leave, and makes it if it doesn't.
    stop() {
        if (this.stopped) return;
        const child = this.child;
        if (!child) {
            this.stopped = true;
            return;
        }
        const timer = setTimeout(() => child.kill(), 2000);
        child.on('close', () => clearTimeout(timer));
        this.request('shutdown', null).then(() => {
            this.write({ method: 'exit' });
            this.stopped = true;
        }, () => {});
    }
}

module.exports = { Client, ServerError, messageReader, frame };
