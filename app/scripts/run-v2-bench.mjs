import { spawnSync } from 'node:child_process';
import path from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const vitestBin = path.resolve(here, '../node_modules/vitest/vitest.mjs');

const result = spawnSync(
  process.execPath,
  [vitestBin, 'run', 'src/bench/v2AbBench.test.ts', '--reporter=verbose'],
  {
    stdio: 'inherit',
    env: { ...process.env, OMG_BENCH_REPORT: '1' },
  },
);

process.exit(result.status ?? 1);
