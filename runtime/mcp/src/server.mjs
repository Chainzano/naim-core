import { createServer as createHttpServer } from 'node:http';
import { pathToFileURL } from 'node:url';
import { McpServer } from '@modelcontextprotocol/server';
import { NodeStreamableHTTPServerTransport } from '@modelcontextprotocol/node';
import { z } from 'zod';

const object = z.record(z.string(), z.unknown());
const options = z.object({
  select: z.array(z.string().max(200)).max(20).optional(),
  limit: z.number().int().min(1).max(100).optional(),
  offset: z.number().int().min(0).optional(),
  detail: z.boolean().optional(),
  type: z.string().max(100).optional(),
  query: z.string().max(200).optional(),
}).strict().optional();
const tools = {
  naim_discover: {
    description: 'Find permitted NAIM operations. Filter by module or query; schemas are loaded only with naim_describe.',
    inputSchema: z.object({ module: z.string().max(40).optional(), query: z.string().max(200).optional(), options }).strict(),
    readOnly: true,
  },
  naim_describe: {
    description: 'Read the input schema of one permitted NAIM operation before calling it.',
    inputSchema: z.object({ operation: z.string().min(1).max(100), options }).strict(),
    readOnly: true,
  },
  naim_read: {
    description: 'Read NAIM data with a discovered operation. Use select JSON pointers, pages and cursors. Full run graphs require detail=true.',
    inputSchema: z.object({ operation: z.string().min(1).max(100), arguments: object.optional(), options }).strict(),
    readOnly: true,
  },
  naim_apply: {
    description: 'Perform a permitted NAIM change. Use a unique stable request_id per intended change; retain it across retries. GPU work obeys the key and run budgets.',
    inputSchema: z.object({ operation: z.string().min(1).max(100), arguments: object.optional(), request_id: z.string().min(1).max(128), options }).strict(),
    readOnly: false,
  },
};

function reply(response, status, value) {
  response.writeHead(status, { 'content-type': 'application/json', 'cache-control': 'no-store', 'x-content-type-options': 'nosniff' });
  response.end(JSON.stringify(value));
}

async function controllerJson(response) {
  const limit = 128 * 1024;
  const reader = response.body?.getReader();
  if (!reader) throw new Error('Controller returned no JSON body.');
  try {
    if (Number(response.headers.get('content-length')) > limit) {
      throw new Error('Controller result exceeded the response limit.');
    }
    const chunks = [];
    let bytes = 0;
    while (true) {
      const { done, value } = await reader.read();
      if (done) break;
      bytes += value.byteLength;
      if (bytes > limit) throw new Error('Controller result exceeded the response limit.');
      chunks.push(value);
    }
    return JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(Buffer.concat(chunks, bytes)));
  } finally {
    await reader.cancel().catch(() => {});
    reader.releaseLock();
  }
}

export function createNaimMcpServer({ controller, allowedOrigins = [], allowedHosts = ['127.0.0.1', 'localhost'], fetchImpl = fetch }) {
  const base = new URL(controller);
  if (!['http:', 'https:'].includes(base.protocol) || base.username || base.password || base.search || base.hash) {
    throw new Error('Use a configured HTTP Controller origin without credentials.');
  }
  let active = 0;
  async function backend(path, authorization, payload, timeout = 60_000) {
    const response = await fetchImpl(new URL(`/api/v1/mcp/${path}`, base), {
      method: 'POST', headers: { authorization, 'content-type': 'application/json' },
      body: JSON.stringify(payload), redirect: 'error', signal: AbortSignal.timeout(timeout),
    });
    return { status: response.status, data: await controllerJson(response) };
  }
  return createHttpServer(async (request, response) => {
    const url = new URL(request.url ?? '/', 'http://localhost');
    if (url.pathname === '/health' && request.method === 'GET') return reply(response, 200, { status: 'ok' });
    if (url.pathname !== '/mcp' || url.search) return reply(response, 404, { code: 'not_found' });
    let host;
    try { host = new URL(`http://${request.headers.host}`).hostname; }
    catch { return reply(response, 400, { code: 'invalid_host' }); }
    if (!allowedHosts.includes(host)) return reply(response, 403, { code: 'host_forbidden' });
    const origin = request.headers.origin;
    if (origin && !allowedOrigins.includes(origin)) return reply(response, 403, { code: 'origin_forbidden' });
    const authorization = request.headers.authorization;
    if (typeof authorization !== 'string' || !/^Bearer naim_(key|mcp|sa)_/.test(authorization) || authorization.length > 300) {
      response.setHeader('www-authenticate', 'Bearer realm="NAIM MCP"');
      return reply(response, 401, { code: 'mcp_key_required' });
    }
    if (active >= 64) return reply(response, 503, { code: 'mcp_busy' });
    active++;
    let server, transport;
    try {
      const authenticated = await backend('authorize', authorization, {}, 10_000);
      if (authenticated.status !== 200) return reply(response, authenticated.status, { code: authenticated.status === 401 ? 'mcp_key_invalid' : 'mcp_authorization_unavailable' });
      if (!['POST', 'GET', 'DELETE'].includes(request.method)) return reply(response, 405, { code: 'method_not_allowed' });
      let body;
      if (request.method === 'POST') {
        const chunks = []; let bytes = 0;
        for await (const chunk of request) {
          bytes += chunk.length;
          if (bytes > 2 * 1024 * 1024) return reply(response, 413, { code: 'request_too_large' });
          chunks.push(chunk);
        }
        try { body = JSON.parse(new TextDecoder('utf-8', { fatal: true }).decode(Buffer.concat(chunks))); }
        catch { return reply(response, 400, { code: 'invalid_json' }); }
      }
      server = new McpServer({ name: 'naim', version: '1.0.0' }, { maxToolInputElements: 50_000 });
      for (const [name, tool] of Object.entries(tools)) {
        server.registerTool(name, {
          description: tool.description, inputSchema: tool.inputSchema,
          annotations: { readOnlyHint: tool.readOnly, destructiveHint: !tool.readOnly, openWorldHint: false },
        }, async (input) => {
          const result = await backend('invoke', authorization, { ...input, tool: name });
          const failed = result.status >= 400 || (result.data.status_code ?? 200) >= 400;
          return { isError: failed, structuredContent: result.data,
            content: [{ type: 'text', text: JSON.stringify(result.data) }] };
        });
      }
      transport = new NodeStreamableHTTPServerTransport({ sessionIdGenerator: undefined, enableJsonResponse: true });
      await server.connect(transport);
      await transport.handleRequest(request, response, body);
    } catch {
      if (!response.headersSent) reply(response, 502, { code: 'controller_unavailable', message: 'Read the target state before retrying a change.' });
      else response.end();
    } finally {
      active--;
      await transport?.close().catch(() => {});
      await server?.close().catch(() => {});
    }
  });
}

if (process.argv[1] && import.meta.url === pathToFileURL(process.argv[1]).href) {
  const server = createNaimMcpServer({
    controller: process.env.NAIM_CONTROLLER_UPSTREAM ?? 'http://controller:18080',
    allowedHosts: (process.env.NAIM_MCP_ALLOWED_HOSTS ?? 'localhost,127.0.0.1').split(',').map((s) => s.trim()).filter(Boolean),
    allowedOrigins: (process.env.NAIM_MCP_ALLOWED_ORIGINS ?? '').split(',').map((s) => s.trim()).filter(Boolean),
  });
  server.requestTimeout = 70_000;
  server.headersTimeout = 15_000;
  server.listen(Number(process.env.PORT ?? 18085), process.env.LISTEN_HOST ?? '127.0.0.1');
  const shutdown = () => server.close(() => process.exit(0));
  process.on('SIGTERM', shutdown); process.on('SIGINT', shutdown);
}
