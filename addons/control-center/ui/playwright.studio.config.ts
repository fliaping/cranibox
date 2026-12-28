import { defineConfig } from '@playwright/test';

// The standalone desktop shell runs without a container workspace or a separate herdr service.
export default defineConfig({
  testDir: './tests',
  testMatch: ['**/studio.spec.ts', '**/virtual-display.spec.ts', '**/updates.spec.ts', '**/app.spec.ts'],
  grep: /virtual-display\.spec\.ts|updates\.spec\.ts|studio\.spec\.ts|device detail has|one navigation|macOS permission|granted switch|setup guide|capabilities page|device pairing uses|command palette finds|desktop app settings|unattended settings|language setting supports/,
  workers: 1,
  reporter: 'list',
  globalSetup: './tests/studio-setup.ts',
  use: {
    channel: process.env.PLAYWRIGHT_CHANNEL || undefined,
    baseURL: 'http://127.0.0.1:19088',
    storageState: process.env.CRANIBOX_STUDIO_STATE,
  },
});
