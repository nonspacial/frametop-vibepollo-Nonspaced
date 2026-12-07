import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';
import test from 'node:test';
import ts from 'typescript';

// Execute the production editor's pure canvas geometry. Vue rendering is a
// separate integration boundary.
const component = readFileSync(new URL('../components/devices/DisplayTopologyEditor.vue', import.meta.url), 'utf8');
const script = component.split('<script setup lang="ts">')[1]!.split('</script>')[0]!;
const parsed = ts.createSourceFile('DisplayTopologyEditor.ts', script, ts.ScriptTarget.Latest, true);
const declarations = parsed.statements
  .filter(
    (statement) =>
      (ts.isFunctionDeclaration(statement) && ['footprint', 'canvasRect'].includes(statement.name?.text ?? '')) ||
      (ts.isVariableStatement(statement) &&
        statement.declarationList.declarations.some(
          (declaration) => ts.isIdentifier(declaration.name) && ['canvasScale', 'canvasInset'].includes(declaration.name.text),
        )),
  )
  .map((statement) => statement.getText(parsed))
  .join('\n');
const code = ts.transpileModule(declarations, { compilerOptions: { target: ts.ScriptTarget.ES2022 } }).outputText;
const context = vm.createContext({});
vm.runInContext(`${code}\nthis.canvasRect = canvasRect;`, context);
type Rect = { left: number; top: number; width: number; height: number };
const rect = (x: number, y: number, width: number, height: number): Rect =>
  context.canvasRect(
    { desired_position: { x, y }, layout_size: { width, height }, mode: { width: width * 2, height: height * 2, refresh_hz: 60 } },
    { x: 0, y: 0 },
  );

test('displays that touch on the desktop touch on the canvas, however small', () => {
  // 1920x1080 at 150% covers 1280x720 desktop units.
  const left = rect(0, 0, 1280, 720);
  const right = rect(1280, 0, 1280, 720);
  const below = rect(0, 720, 1280, 720);
  assert.equal(left.left + left.width, right.left);
  assert.equal(left.top + left.height, below.top);
});

test('canvas sizes come from the layout size, not the native mode', () => {
  // 3840x2160 at 170% covers 2259x1271.
  const scaled = rect(0, 0, 2259, 1271);
  const next = rect(2259, 0, 2259, 1271);
  assert.equal(scaled.left + scaled.width, next.left);
  assert.ok(Math.abs(scaled.width - 2259 / 18) <= 1);
});

test('a display at 250% keeps its 16 px canvas height', () => {
  // 1280x720 at 250% covers 512x288 desktop units.
  const upper = rect(0, 0, 512, 288);
  const lower = rect(0, 288, 512, 288);
  assert.equal(upper.height, 16);
  assert.equal(upper.top + upper.height, lower.top);
});

test('a display button adds no padding or border to its canvas rectangle', () => {
  const style = component.split('<style')[1]!;
  const rule = style.match(/\.topology-node \{([^}]*)\}/)?.[1] ?? '';
  assert.match(rule, /box-sizing:border-box/);
  assert.match(rule, /padding:0[;\s]/);
  assert.match(rule, /border:0[;\s]/);
  assert.doesNotMatch(rule, /min-(width|height)/);
});
