import fs from 'node:fs';
import path from 'node:path';

import { Language, Parser } from '@willbooster/web-tree-sitter';
import { expect, test } from 'vitest';

import { generationInputMtime } from '../helpers/generationInputs.js';

const Root = path.join(import.meta.dirname, '../..');
// The Wasm build is the one the package ships.
const WasmPath = path.join(Root, 'tree-sitter-java.wasm');
await Parser.init();
const parser = new Parser();
parser.setLanguage(await Language.load(WasmPath));

// The tests load the existing Wasm build, so a check against a stale one would miss an edit that restores the slowdown.
test('uses a Wasm build built from the current parser', () => {
  const sources = ['grammar.js', 'src/parser.c', 'src/tree_sitter/parser.h'].map(
    (name) => fs.statSync(path.join(Root, name)).mtimeMs
  );
  expect(
    Math.max(generationInputMtime(Root), ...sources) > fs.statSync(WasmPath).mtimeMs,
    'generation inputs or src/ changed after the Wasm build was built; run `bun run build/ci`'
  ).toBe(false);
});

// Consumers parse files being edited, so recovering from many errors must stay linear: ten times the lines take about
// ten times as long, against a hundred times for quadratic recovery. The ratio catches a cost that grows faster than
// the input even on a slow CI runner. The parses are timed in the CPU time of the thread that runs them: wall-clock
// time is inflated unevenly by the test files running alongside, and the process's CPU time also counts the engine's
// background threads, which compile the Wasm build and collect garbage during the parses. 2,000 and 20,000 lines are
// measured after warm-up parses and in alternation, each keeping its fastest run; their ratio is about 10 locally, and
// 18 leaves a margin over that while failing for growth faster than about n^1.25.
test('recovers from an error on each line in linear time', { timeout: 60_000 }, () => {
  const small = '# a\n'.repeat(2000);
  const large = '# a\n'.repeat(20_000);
  expectLinearParsing(small, large);
});

test('recovers from malformed record components in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(malformedRecordSource(500), malformedRecordSource(5000));
});

test.each([' -> {}', ': break;'])(
  'recovers from constant switch guards in linear time with %s',
  { timeout: 60_000 },
  (ending) => {
    expectLinearParsing(constantGuardSource(200, ending), constantGuardSource(2000, ending));
  }
);

test('parses repeated array dimensions in linear time', { timeout: 60_000 }, () => {
  const small = `class C { int${'[]'.repeat(500)} value; }`;
  const large = `class C { int${'[]'.repeat(5000)} value; }`;
  expectLinearParsing(small, large, false);
});

test('parses repeated Unicode-backed backslash escapes in linear time', { timeout: 60_000 }, () => {
  const escape = '\\u005c\\';
  const small = `class C { String value = "${escape.repeat(500)}"; }`;
  const large = `class C { String value = "${escape.repeat(5000)}"; }`;
  expectLinearParsing(small, large, false);
});

test('parses Unicode-encoded tokens and comment boundaries in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(unicodeSource(300), unicodeSource(3000), false);
});

test('recovers from keywords spelled with Unicode escapes in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(escapedKeywordSource(300), escapedKeywordSource(3000));
});

test('recovers from unterminated Unicode-encoded comments in linear time', { timeout: 60_000 }, () => {
  const opening = String.raw`\u002f\u002a body `;
  expectLinearParsing(opening.repeat(500), opening.repeat(5000));
});

test('recovers from an unterminated string literal on each line in linear time', { timeout: 60_000 }, () => {
  const line = 'String text = "a } b;\n';
  expectLinearParsing(`class C { void f() {\n${line.repeat(2000)}`, `class C { void f() {\n${line.repeat(20_000)}`);
});

test('parses long string literals and text blocks in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(longLiteralSource(100_000), longLiteralSource(1_000_000), false);
});

test('recovers from an unterminated long text block in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(
    `class C { String text = """\n${'a'.repeat(100_000)}`,
    `class C { String text = """\n${'a'.repeat(1_000_000)}`
  );
});

function longLiteralSource(length: number): string {
  return `class C { String text = "${'a'.repeat(length)}"; String block = """\n${`${'b'.repeat(99)}\n`.repeat(length / 100)}"""; }`;
}

function constantGuardSource(count: number, ending: string): string {
  const labels = Array.from({ length: count }, (_, index) => `case ${index} when true${ending}`).join('\n');
  return `class C { void f(int n) { switch (n) {\n${labels}\n} } }`;
}

function malformedRecordSource(count: number): string {
  return `record C(${Array.from({ length: count }, (_, index) => `${index % 20 === 0 ? 'final ' : ''}int value${index}`).join(',')}) {}`;
}

function escapedKeywordSource(count: number): string {
  return (
    String.raw`cl\u0061ss C {` +
    Array.from({ length: count }, (_, index) => String.raw`\u0069nt field${index} = 1; v\u006fid f${index}() {}`).join(
      '\n'
    ) +
    '}'
  );
}

function unicodeSource(count: number): string {
  return (
    String.raw`class C \u007b` +
    Array.from(
      { length: count },
      (_, index) => String.raw`int field${index}\u003d\u0031\u003b\u002f\u002f comment\u000a`
    ).join('') +
    String.raw`\u007d`
  );
}

function expectLinearParsing(small: string, large: string, expectedError = true): void {
  parseCpuTime(large, expectedError);
  parseCpuTime(large, expectedError);
  let smallFastest = Infinity;
  let largeFastest = Infinity;
  for (let run = 0; run < 5; run++) {
    smallFastest = Math.min(smallFastest, parseCpuTime(small, expectedError));
    largeFastest = Math.min(largeFastest, parseCpuTime(large, expectedError));
  }
  expect(largeFastest / smallFastest).toBeLessThan(18);
}

function parseCpuTime(source: string, expectedError = true): number {
  const start = process.threadCpuUsage();
  let elapsed = 0;
  let parses = 0;
  // Individual parses can finish within one CPU timer tick on ARM runners.
  do {
    const tree = parser.parse(source);
    if (!tree) throw new Error('The parser returned no tree');
    const { hasError } = tree.rootNode;
    tree.delete();
    expect(hasError).toBe(expectedError);
    parses++;
    const { system, user } = process.threadCpuUsage(start);
    elapsed = system + user;
  } while (elapsed < 20_000);
  return elapsed / parses;
}
