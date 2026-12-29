import fs from 'node:fs';
import path from 'node:path';

import { Language, Parser } from '@willbooster/web-tree-sitter';
import { expect, test } from 'vitest';

const Root = path.join(import.meta.dirname, '../..');
const WasmPath = path.join(Root, 'tree-sitter-java.wasm');
await Parser.init();
const parser = new Parser();
parser.setLanguage(await Language.load(WasmPath));

// The tests load the existing Wasm build, so a check against a stale one would miss an edit that restores the slowdown.
test('uses a Wasm build built from the current parser', () => {
  const sources = ['tree-sitter.json', 'grammar.js', 'src/parser.c', 'src/scanner.c', 'src/tree_sitter/parser.h'].map(
    (name) => fs.statSync(path.join(Root, name)).mtimeMs
  );
  expect(
    Math.max(...sources) > fs.statSync(WasmPath).mtimeMs,
    'generation inputs or src/ changed after the Wasm build was built; run `bun run build/ci`'
  ).toBe(false);
});

// Consumers parse files being edited, so recovering from many errors must stay linear: ten times the lines take about
// ten times as long, against a hundred times for quadratic recovery. The ratio catches a cost that grows faster than
// the input even on a slow CI runner. The parses are timed in the CPU time of the thread that runs them: wall-clock
// time is inflated unevenly by the test files running alongside, and the process's CPU time also counts the engine's
// background threads, which compile the Wasm build and collect garbage during the parses.
test('recovers from an error on each line in linear time', { timeout: 60_000 }, () => {
  const small = '# a\n'.repeat(2000);
  const large = '# a\n'.repeat(20_000);
  expectLinearParsing(small, large);
});

test('parses repeated array dimensions in linear time', { timeout: 60_000 }, () => {
  const small = `class C { int${'[]'.repeat(500)} value; }`;
  const large = `class C { int${'[]'.repeat(5000)} value; }`;
  expectLinearParsing(small, large, false);
});

test('parses repeated parenthesized operands before a sign in linear time', { timeout: 60_000 }, () => {
  const small = `class C { int value = ${'(a) - '.repeat(500)}b; }`;
  const large = `class C { int value = ${'(a) - '.repeat(5000)}b; }`;
  expectLinearParsing(small, large, false);
});

test('parses repeated Unicode-backed backslash escapes in linear time', { timeout: 60_000 }, () => {
  const escape = '\\u005c\\';
  const small = `class C { String value = "${escape.repeat(500)}"; }`;
  const large = `class C { String value = "${escape.repeat(5000)}"; }`;
  expectLinearParsing(small, large, false);
});

test('parses Unicode-encoded identifiers in linear time', { timeout: 60_000 }, () => {
  expectLinearParsing(unicodeSource(300), unicodeSource(3000), false);
});

test('parses repeated openings of an unterminated comment in linear time', { timeout: 60_000 }, () => {
  const opening = '/* body\n';
  expectLinearParsing(opening.repeat(20_000), opening.repeat(200_000));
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

function unicodeSource(count: number): string {
  return (
    'class C {' + Array.from({ length: count }, (_, index) => String.raw`int f\u0069eld${index} = 1;`).join('') + '}'
  );
}

function expectLinearParsing(small: string, large: string, expectedError = true): void {
  parseCpuTime(large, expectedError);
  parseCpuTime(large, expectedError);
  const limit = 18;
  const samples = 5;
  let smallFastest = Infinity;
  let largeFastest = Infinity;
  let largeRuns = 0;
  // Interleave the sizes to sample similar CPU speeds. A faster small batch can undo an earlier pass.
  for (let smallRuns = 1; smallRuns <= samples; smallRuns++) {
    smallFastest = Math.min(smallFastest, parseCpuTime(small, expectedError));
    const largeBudget = smallRuns === samples ? samples : largeRuns + 1;
    while (largeRuns < largeBudget && largeFastest / smallFastest >= limit) {
      largeFastest = Math.min(largeFastest, parseCpuTime(large, expectedError));
      largeRuns++;
    }
  }
  expect(largeFastest / smallFastest).toBeLessThan(limit);
}

function parseCpuTime(source: string, expectedError: boolean): number {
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
