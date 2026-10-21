FROM node:24-alpine AS dependencies
WORKDIR /app
COPY runtime/mcp/package.json runtime/mcp/package-lock.json ./
RUN npm ci --omit=dev --ignore-scripts --no-fund --no-audit

FROM node:24-alpine
LABEL org.opencontainers.image.title="NAIM private MCP"
WORKDIR /app
COPY --from=dependencies /app/node_modules ./node_modules
COPY runtime/mcp/package.json ./
COPY runtime/mcp/src/server.mjs ./src/server.mjs
USER node
ENV PORT=18085 LISTEN_HOST=0.0.0.0
EXPOSE 18085
CMD ["node", "src/server.mjs"]
