import { test } from 'node:test';
import assert from 'node:assert/strict';
import { once } from 'node:events';
import { createServer } from 'node:http';
import { Client, StreamableHTTPClientTransport } from '@modelcontextprotocol/client';
import { createNaimMcpServer } from './server.mjs';

async function listen(server) {
  server.listen(0, '127.0.0.1'); await once(server, 'listening');
  return `http://127.0.0.1:${server.address().port}`;
}
function close(server) {
  server.closeAllConnections();
  return new Promise((resolve) => server.close(resolve));
}

test('oversized Controller streams are cancelled before the rest is received', async () => {
  let reads = 0;
  let cancelled = false;
  const mcp = createNaimMcpServer({ controller: 'http://controller.invalid', fetchImpl: async () => new Response(
    new ReadableStream({
      pull(controller) { reads++; controller.enqueue(new Uint8Array(70 * 1024)); },
      cancel() { cancelled = true; },
    }, { highWaterMark: 0 }),
  ) });
  const base = await listen(mcp);
  try {
    const result = await fetch(`${base}/mcp`, { method: 'POST', headers: { authorization: 'Bearer naim_mcp_fixture' } });
    assert.equal(result.status, 502);
    assert.equal(reads, 2);
    assert.equal(cancelled, true);
  } finally { await close(mcp); }
});

test('Controller response size is bounded in bytes for multilingual text', async () => {
  const mcp = createNaimMcpServer({ controller: 'http://controller.invalid', fetchImpl: async () =>
    new Response(JSON.stringify({ text: 'я'.repeat(70 * 1024) })) });
  const base = await listen(mcp);
  try {
    const result = await fetch(`${base}/mcp`, { method: 'POST', headers: { authorization: 'Bearer naim_mcp_fixture' } });
    assert.equal(result.status, 502);
  } finally { await close(mcp); }
});

test('official clients remain isolated, permissions refresh, and errors are tool errors', async () => {
  const disabled = new Set(); const calls = []; let unavailable = false;
  const controller = createServer(async (req, res) => {
    let text = ''; for await (const chunk of req) text += chunk;
    const body = JSON.parse(text); const key = req.headers.authorization;
    calls.push({ path: req.url, key, body });
    res.setHeader('content-type', 'application/json');
    if (!['Bearer naim_mcp_alpha', 'Bearer naim_mcp_beta'].includes(key) || disabled.has(key)) {
      res.writeHead(401); res.end(JSON.stringify({ code: 'mcp_key_invalid' })); return;
    }
    if (req.url.endsWith('/authorize') && unavailable) { res.writeHead(503); res.end(JSON.stringify({ code: 'mcp_operation_unavailable' })); return; }
    if (req.url.endsWith('/authorize')) { res.end(JSON.stringify({ principal: { key_id: key } })); return; }
    if (body.operation === 'forbidden') {
      res.writeHead(403); res.end(JSON.stringify({ code: 'operation_forbidden' })); return;
    }
    res.end(JSON.stringify({ data: { principal: key, operation: body.operation ?? body.tool }, status_code: 200 }));
  });
  const controllerUrl = await listen(controller);
  const mcp = createNaimMcpServer({ controller: controllerUrl });
  const base = await listen(mcp);
  const clients = [];
  try {
    assert.equal((await fetch(`${base}/mcp`, { method: 'POST' })).status, 401);
    assert.equal((await fetch(`${base}/mcp`, { method: 'POST', headers: { authorization: 'Bearer naim_mcp_alpha', origin: 'https://untrusted.invalid' } })).status, 403);
    assert.equal((await fetch(`${base}/mcp?key=naim_mcp_alpha`, { method: 'POST' })).status, 404);
    for (const id of ['alpha', 'beta']) {
      const client = new Client({ name: `test-${id}`, version: '1' });
      await client.connect(new StreamableHTTPClientTransport(new URL(`${base}/mcp`), {
        requestInit: { headers: { Authorization: `Bearer naim_mcp_${id}` } },
      }));
      clients.push(client);
    }
    const list = await clients[0].listTools();
    assert.deepEqual(list.tools.map((item) => item.name).sort(), ['naim_apply', 'naim_describe', 'naim_discover', 'naim_read']);
    assert.ok(JSON.stringify(list).length < 8000, 'tool discovery is not compact');
    const results = await Promise.all(clients.map((client) => client.callTool({ name: 'naim_read', arguments: { operation: 'system.status' } })));
    assert.equal(results[0].structuredContent.data.principal, 'Bearer naim_mcp_alpha');
    assert.equal(results[1].structuredContent.data.principal, 'Bearer naim_mcp_beta');
    const denied = await clients[0].callTool({ name: 'naim_read', arguments: { operation: 'forbidden' } });
    assert.equal(denied.isError, true);
    const changed = await clients[1].callTool({ name: 'naim_apply', arguments: { operation: 'training.start', request_id: 'change-1', arguments: { id: 'draft-1', body: { revision: 1 } } } });
    assert.equal(changed.isError, false);
    const sent = calls.find((item) => item.body.request_id === 'change-1');
    assert.equal(sent.key, 'Bearer naim_mcp_beta');
    assert.equal(sent.body.tool, 'naim_apply');
    unavailable = true;
    const temporaryFailure = await fetch(`${base}/mcp`, { method: 'POST', headers: { authorization: 'Bearer naim_mcp_alpha' } });
    assert.equal(temporaryFailure.status, 503);
    assert.equal((await temporaryFailure.json()).code, 'mcp_authorization_unavailable');
    unavailable = false;
    disabled.add('Bearer naim_mcp_alpha');
    await assert.rejects(() => clients[0].listTools());
    assert.equal((await clients[1].listTools()).tools.length, 4);
  } finally {
    await Promise.all(clients.map((client) => client.close().catch(() => {})));
    await close(mcp); await close(controller);
  }
});
