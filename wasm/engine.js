const encoder = new TextEncoder();
const decoder = new TextDecoder();

const OPERATORS = { '=': 1, '!=': 2, '<': 3, '<=': 4, '>': 5, '>=': 6, in: 7, 'is null': 8, 'not null': 9 };
const KINDS = { none: 0, real: 1, integer: 2, text: 3, flag: 4, integers: 5, texts: 6 };
const MEASURES = { count_rows: 1, count: 2, sum: 3, min: 4, max: 5 };
const TYPES = { 0: 'boolean', 1: 'int32', 2: 'int64', 4: 'float', 5: 'double', 6: 'text' };
const STATUS = ['ok', 'argument', 'memory', 'io', 'format', 'unsupported'];
const ALL_COLUMNS = 0xffffffff;

class PlanWriter {
  constructor() { this.parts = []; this.size = 0; }
  push(bytes) { this.parts.push(bytes); this.size += bytes.byteLength; }
  u8(value) { this.push(Uint8Array.of(value)); }
  u32(value) { const b = new Uint8Array(4); new DataView(b.buffer).setUint32(0, value, true); this.push(b); }
  i64(value) { const b = new Uint8Array(8); new DataView(b.buffer).setBigInt64(0, BigInt(value), true); this.push(b); }
  f64(value) { const b = new Uint8Array(8); new DataView(b.buffer).setFloat64(0, value, true); this.push(b); }
  text(value) { const b = encoder.encode(value); this.u32(b.byteLength); this.push(b); }
  bytes() { const out = new Uint8Array(this.size); let at = 0; for (const p of this.parts) { out.set(p, at); at += p.byteLength; } return out; }
}

function normalizeFilter(entry) {
  if (Array.isArray(entry)) {
    const [column, op, value] = entry;
    return { column, op, value };
  }
  return entry;
}

function integerOf(value) {
  if (typeof value === 'bigint') return value;
  if (Number.isSafeInteger(value)) return BigInt(value);
  throw new Error('Numeric set accepts only integers: ' + value);
}

function writeOperand(plan, op, value) {
  if (op === 'is null' || op === 'not null') { plan.u8(KINDS.none); return; }
  if (op === 'in') {
    const items = Array.from(value);
    if (items.every(item => typeof item === 'string')) {
      plan.u8(KINDS.texts); plan.u32(items.length);
      for (const item of items) plan.text(item);
      return;
    }
    plan.u8(KINDS.integers); plan.u32(items.length);
    for (const item of items) plan.i64(integerOf(item));
    return;
  }
  if (typeof value === 'string') { plan.u8(KINDS.text); plan.text(value); return; }
  if (typeof value === 'boolean') { plan.u8(KINDS.flag); plan.u8(value ? 1 : 0); return; }
  if (typeof value === 'bigint') { plan.u8(KINDS.integer); plan.i64(value); return; }
  if (typeof value === 'number' && Number.isSafeInteger(value)) { plan.u8(KINDS.integer); plan.i64(value); return; }
  if (typeof value === 'number') { plan.u8(KINDS.real); plan.f64(value); return; }
  throw new Error('Unsupported operand: ' + String(value));
}

export function buildPlan(spec) {
  const filters = (spec.where ?? []).map(normalizeFilter);
  const groupBy = spec.groupBy ?? [];
  const measures = spec.measures ?? [];
  const aggregate = groupBy.length > 0 || measures.length > 0;
  if (aggregate && spec.select) throw new Error('Use select or groupBy/measures, not both');
  const everything = !aggregate && (spec.select === undefined || spec.select === '*');
  const names = [];
  const reference = name => {
    if (typeof name !== 'string' || !name) throw new Error('Invalid column name');
    let index = names.indexOf(name);
    if (index < 0) { index = names.length; names.push(name); }
    return index;
  };
  const filterRefs = filters.map(f => {
    if (!(f.op in OPERATORS)) throw new Error('Unknown operator: ' + f.op);
    return reference(f.column);
  });
  const selectRefs = aggregate || everything ? [] : spec.select.map(reference);
  const groupRefs = groupBy.map(reference);
  const measureRefs = measures.map(m => {
    if (!(m.op in MEASURES)) throw new Error('Unknown measure: ' + m.op);
    return m.op === 'count_rows' ? 0 : reference(m.column);
  });
  const plan = new PlanWriter();
  plan.u32(names.length);
  for (const name of names) plan.text(name);
  plan.u32(filters.length);
  filters.forEach((f, i) => { plan.u32(filterRefs[i]); plan.u8(OPERATORS[f.op]); writeOperand(plan, f.op, f.value); });
  if (aggregate) {
    plan.u8(2);
    plan.u32(groupRefs.length);
    for (const ref of groupRefs) plan.u32(ref);
    plan.u32(measures.length);
    measures.forEach((m, i) => { plan.u8(MEASURES[m.op]); plan.u32(measureRefs[i]); plan.text(m.as ?? (m.op === 'count_rows' ? 'count' : m.op + '(' + m.column + ')')); });
  } else {
    plan.u8(1);
    if (everything) plan.u32(ALL_COLUMNS);
    else { plan.u32(selectRefs.length); for (const ref of selectRefs) plan.u32(ref); }
  }
  return plan.bytes();
}

function typedValues(type, unsigned, buffer, offset, length) {
  const slice = buffer.slice(offset, offset + length);
  switch (type) {
    case 0: return new Uint8Array(slice);
    case 1: return unsigned ? new Uint32Array(slice) : new Int32Array(slice);
    case 2: return unsigned ? new BigUint64Array(slice) : new BigInt64Array(slice);
    case 4: return new Float32Array(slice);
    case 5: return new Float64Array(slice);
    case 6: return new Uint32Array(slice);
    default: throw new Error('Unsupported type ' + type);
  }
}

export function decodeResult(buffer) {
  const view = new DataView(buffer);
  const bytes = new Uint8Array(buffer);
  let position = 0;
  const u32 = () => { const v = view.getUint32(position, true); position += 4; return v; };
  if (u32() !== 0x31515150) throw new Error('Output without expected signature');
  const rows = u32();
  const count = u32();
  const columns = [];
  for (let i = 0; i < count; i++) {
    const length = u32();
    const name = decoder.decode(bytes.subarray(position, position + length));
    position += length;
    const [type, logical, nullable, dictionary, unsigned] = bytes.subarray(position, position + 8);
    position += 8;
    columns.push({ name, type: TYPES[type], typeCode: type, logical, nullable: nullable === 1, dictionary: dictionary === 1, unsigned: unsigned === 1 });
  }
  const block = () => {
    const length = u32();
    position = (position + 7) & ~7;
    const start = position;
    position += length;
    return { start, length };
  };
  for (const column of columns) {
    if (column.nullable) { const b = block(); column.valid = new Uint8Array(buffer.slice(b.start, b.start + b.length)); }
    const values = block();
    column.values = typedValues(column.typeCode, column.unsigned, buffer, values.start, values.length);
    if (column.dictionary) {
      const offsets = block();
      const text = block();
      const ends = new Uint32Array(buffer.slice(offsets.start, offsets.start + offsets.length));
      const words = [];
      for (let s = 0; s + 1 < ends.length; s++) words.push(decoder.decode(bytes.subarray(text.start + ends[s], text.start + ends[s + 1])));
      column.words = words;
    }
  }
  if (position !== buffer.byteLength) throw new Error('Output with unexpected size');
  return { rows, columns };
}

export function valueAt(column, row) {
  if (column.nullable && !column.valid[row]) return null;
  if (column.dictionary) return column.words[column.values[row]];
  if (column.typeCode === 0) return column.values[row] === 1;
  return column.values[row];
}

export function toObjects(result) {
  const out = new Array(result.rows);
  for (let row = 0; row < result.rows; row++) {
    const item = {};
    for (const column of result.columns) item[column.name] = valueAt(column, row);
    out[row] = item;
  }
  return out;
}

export function column(result, name) {
  const found = result.columns.find(c => c.name === name);
  if (!found) throw new Error('Column missing from result: ' + name);
  return found;
}

export function createEngine(module, options = {}) {
  let shared = null;
  const files = new Map();
  let nextHandle = 1;
  const imports = () => ({
    env: {
      pqq_host_read(handle, offset, pointer, length) {
        const source = files.get(handle);
        if (!source || offset < 0 || offset + length > source.byteLength) return 1;
        new Uint8Array(instance().exports.memory.buffer, pointer, length).set(source.subarray(offset, offset + length));
        return 0;
      },
    },
  });
  let current = null;
  const instance = () => current;
  const open = async () => {
    if (options.reuse && shared) return shared;
    const created = await WebAssembly.instantiate(module, imports());
    created.exports._initialize?.();
    if (options.reuse) shared = created;
    return created;
  };
  return async function query(input, spec, mode = 'stream') {
    const started = performance.now();
    current = await open();
    const wasm = current.exports;
    const instantiated = performance.now();
    const bytes = input instanceof Uint8Array ? input : new Uint8Array(input);
    const plan = buildPlan(spec);
    const planPointer = wasm.pqq_alloc(plan.byteLength);
    if (!planPointer) throw new Error('Out of memory for plan');
    new Uint8Array(wasm.memory.buffer, planPointer, plan.byteLength).set(plan);
    let filePointer = 0;
    let handle = 0;
    if (mode === 'copy') {
      filePointer = wasm.pqq_alloc(bytes.byteLength);
      if (!filePointer) throw new Error('Out of memory for file');
      new Uint8Array(wasm.memory.buffer, filePointer, bytes.byteLength).set(bytes);
    } else {
      handle = nextHandle++;
      files.set(handle, bytes);
    }
    const prepared = performance.now();
    wasm.pqq_reset_peak();
    const status = mode === 'copy' ? wasm.pqq_query_memory(filePointer, bytes.byteLength, planPointer, plan.byteLength) : wasm.pqq_query_host(handle, bytes.byteLength, planPointer, plan.byteLength);
    const executed = performance.now();
    files.delete(handle);
    const peakTrackedBytes = wasm.pqq_peak();
    const stats = { rowGroups: wasm.pqq_row_groups(), skippedRowGroups: wasm.pqq_skipped_row_groups(), selectedRows: wasm.pqq_selected_rows() };
    if (status !== 0) {
      const pointer = wasm.pqq_error();
      const raw = new Uint8Array(wasm.memory.buffer, pointer, 256);
      const message = decoder.decode(raw.subarray(0, raw.indexOf(0)));
      if (filePointer) wasm.pqq_free(filePointer, bytes.byteLength);
      wasm.pqq_free(planPointer, plan.byteLength);
      throw new Error('esp-parquet: ' + (STATUS[status] ?? status) + (message ? ' (' + message + ')' : ''));
    }
    const pointer = wasm.pqq_output();
    const output = wasm.memory.buffer.slice(pointer, pointer + wasm.pqq_output_size());
    wasm.pqq_output_release();
    if (filePointer) wasm.pqq_free(filePointer, bytes.byteLength);
    wasm.pqq_free(planPointer, plan.byteLength);
    const result = decodeResult(output);
    const decoded = performance.now();
    result.stats = { ...stats, peakTrackedBytes, linearMemoryBytes: wasm.memory.buffer.byteLength, outputBytes: output.byteLength };
    result.timings = { instantiateMs: instantiated - started, prepareMs: prepared - instantiated, queryMs: executed - prepared, decodeMs: decoded - executed, totalMs: decoded - started };
    return result;
  };
}
