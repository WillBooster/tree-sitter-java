import { spawn } from 'node:child_process';
import path from 'node:path';

import { expect, test } from 'vitest';

const repositoryRoot = path.resolve(import.meta.dirname, '../..');

const KillMargin = 10_000;

// Vitest may kill the worker before it forwards Ctrl-C. Only the watcher ignores the
// launcher's SIGTERM so it can detect EOF and give Git time to release locks.
const RunInGroup = `
exec 3<&0
trap "" TERM
(
  read -r -t "$1" <&3 || :
  kill -TERM -- -$$
  sleep 0.5
  kill -KILL -- -$$
) &
watcher=$!
trap - TERM
shift
status=0
"$@" </dev/null 3<&- || status=$?
kill -KILL "$watcher"
wait "$watcher" 2>/dev/null || :
exit "$status"
`;

export function testCommand(name: string, command: [string, ...string[]], timeout: number): void {
  const testTimeout = timeout + KillMargin;
  test(
    name,
    async () => {
      // An explicit read timeout overrides even a read-only TMOUT in a Bash startup file.
      const watchSeconds = Math.ceil(testTimeout / 1000).toString();
      const child = spawn('bash', ['-c', RunInGroup, 'bash', watchSeconds, ...command], {
        cwd: repositoryRoot,
        detached: true,
        // The CLI caches compiled parsers by language name in a directory shared by every checkout and reuses one that is
        // newer than the sources, so another checkout's parser could be tested instead of this one, also through a
        // TREE_SITTER_LIBDIR set in the environment.
        env: { ...process.env, TREE_SITTER_LIBDIR: `${repositoryRoot}/.tmp/tree-sitter-lib` },
      });
      let output = '';
      child.stdout.on('data', (data) => (output += data));
      child.stderr.on('data', (data) => (output += data));
      let timedOut = false;
      const timer = setTimeout(() => {
        timedOut = true;
        child.stdin.end();
      }, timeout);
      const exitCode = await new Promise((resolve) => child.on('close', resolve));
      clearTimeout(timer);
      expect(timedOut, output).toBe(false);
      expect(exitCode, output).toBe(0);
    },
    testTimeout
  );
}
