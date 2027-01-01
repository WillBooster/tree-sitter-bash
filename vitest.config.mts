import { playwright } from '@vitest/browser-playwright';
import { defineConfig } from 'vitest/config';

const BrowserTests = 'test/unit/**/*.browser.test.ts';

export default defineConfig({
  test: {
    // tsconfig.json declares the `vitest/globals` types, so the runner must provide those globals.
    globals: true,
    projects: [
      {
        extends: true,
        test: {
          name: 'node',
          // Wasm tier-up during timing samples makes the performance tests compare different compiler tiers.
          execArgv: ['--no-liftoff'],
          globalSetup: 'test/helpers/installCli.ts',
          include: ['test/unit/**/*.test.ts'],
          exclude: [BrowserTests],
          // Concurrent CLI tests can try to build the same cached parser.
          fileParallelism: false,
        },
      },
      {
        extends: true,
        test: {
          name: 'browser',
          include: [BrowserTests],
          browser: {
            enabled: true,
            headless: true,
            instances: [{ browser: 'chromium' }],
            provider: playwright(),
          },
        },
      },
    ],
  },
});
