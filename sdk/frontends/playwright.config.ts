import { defineConfig } from '@playwright/test';
import { existsSync } from 'node:fs';
const localChrome = '/opt/google/chrome/chrome';
export default defineConfig({
  testDir: './tests', testMatch: '*.spec.ts', workers: 1,
  use: { baseURL: 'http://127.0.0.1:4177', viewport: { width: 1440, height: 1000 },
    launchOptions: { executablePath: process.env.CHROME_BIN || (existsSync(localChrome) ? localChrome : undefined) } },
  webServer: { command: 'npm run build && npm exec vite -- preview --host 127.0.0.1 --port 4177 --strictPort', url: 'http://127.0.0.1:4177', reuseExistingServer: false },
});
