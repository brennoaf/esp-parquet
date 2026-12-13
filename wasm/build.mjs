import { execFileSync } from 'node:child_process';
import { mkdir, stat } from 'node:fs/promises';
import { dirname, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = dirname(fileURLToPath(import.meta.url));
const component = resolve(root, '../components/parquet');
const zig = process.env.ZIG ?? 'zig';
const sources = ['pqr_alp', 'pqr_brotli', 'pqr_brotli_tables', 'pqr_codec', 'pqr_column', 'pqr_inflate', 'pqr_reader', 'pqr_rle', 'pqr_thrift', 'pqr_zstd'];
const exported = ['pqq_alloc', 'pqq_free', 'pqq_peak', 'pqq_reset_peak', 'pqq_allocated', 'pqq_output', 'pqq_output_size', 'pqq_output_release', 'pqq_error', 'pqq_row_groups', 'pqq_skipped_row_groups', 'pqq_selected_rows', 'pqq_query_memory', 'pqq_query_host'];
const output = resolve(root, 'dist/esp-parquet-query.wasm');
await mkdir(dirname(output), { recursive: true });
execFileSync(zig, [
  'cc', '-target', 'wasm32-wasi', '-mexec-model=reactor', '-O3', '-std=c11', '-Wall', '-Wextra', '-Werror',
  '-I' + resolve(component, 'include'), '-I' + resolve(component, 'src'),
  resolve(root, 'query.c'), ...sources.map(name => resolve(component, 'src', name + '.c')),
  ...exported.map(name => '-Wl,--export=' + name), '-Wl,-z,stack-size=1048576', '-o', output,
], { stdio: 'inherit' });
console.log(output, (await stat(output)).size);
