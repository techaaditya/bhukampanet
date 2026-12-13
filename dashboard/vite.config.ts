import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

// The bridge server (host/bridge_server.py) listens on 8000. In dev the UI proxies
// /api and /ws to it, so the browser only ever talks to one origin.
export default defineConfig({
  plugins: [react()],
  server: {
    port: 5173,
    proxy: {
      '/api': { target: 'http://127.0.0.1:8000', changeOrigin: false },
      '/ws': { target: 'ws://127.0.0.1:8000', ws: true, changeOrigin: false },
    },
  },
  build: { sourcemap: false, chunkSizeWarningLimit: 700 },
});
