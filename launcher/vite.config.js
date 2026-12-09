import { defineConfig, searchForWorkspaceRoot } from 'vite';

// Tauri expects a fixed dev port and must not have Vite watch the Rust side.
export default defineConfig({
  clearScreen: false,
  server: {
    port: 1420,
    strictPort: true,
    watch: { ignored: ['**/src-tauri/**'] },
    // src/experimental.js imports ../runtime/docs/experimental.json (one list for the launcher and the game's F1 menu)
    fs: { allow: [searchForWorkspaceRoot(process.cwd()), '../runtime/docs'] },
  },
  build: {
    target: 'es2022', // WebView2 is Chromium
    outDir: 'dist',
  },
});
