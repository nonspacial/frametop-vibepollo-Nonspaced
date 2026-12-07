#!/usr/bin/env python3
"""Frametop's KWin window script (src/platform/linux/frametop_kwin_windows.h), run in node
against a stand-in KWin workspace: what it lists, what it moves and what it leaves."""
import argparse
import json
import re
import subprocess
from pathlib import Path

JS = r'''
const assert = require('assert'), vm = require('vm');
const body = BODY;
// A stand-in for KWin 6: outputs with a geometry; windows whose frameGeometry reads as a copy and
// whose output follows where they are put; sendClientToScreen fits a window to an output.
function output(name, x, y, width, height) { return {name, geometry: {x, y, width, height}}; }
function workspaceOf(outputs, windows) {
  return {
    screens: outputs,
    windowList: () => windows,
    // As KWin 6.8 (Window::sendToOutput): fitted to the output, and its transients carried along
    // with it, recursively (here to the output's top left corner, 1,1).
    sendClientToScreen: (w, o) => {
      w._output = o;
      w._geometry = Object.assign({}, o.geometry);
      const carry = (parent) => {
        for (const t of windows) {
          // Its transients list: the ones transient for it, and (X11) its group's group transients,
          // whose transientFor is null (x11window.cpp, KWin 6.8.3).
          if (t.transientFor !== parent && !(parent._groupTransients || []).includes(t)) continue;
          t._output = o;
          t._geometry = {x: o.geometry.x + 1, y: o.geometry.y + 1, width: t._geometry.width, height: t._geometry.height};
          carry(t);
        }
      };
      carry(w);
    },
  };
}
function window(id, out, x, y, width, height, extra = {}) {
  const w = Object.assign({internalId: id, managed: true, deleted: false, normalWindow: true, dialog: false,
                           utility: false, moveable: true, moveableAcrossScreens: true, fullScreen: false,
                           maximizeMode: 0, tile: null, transientFor: null}, extra);
  w._output = out;
  w._geometry = {x: out.geometry.x + x, y: out.geometry.y + y, width, height};
  w._ignoreCopies = !!extra.ignoreCopies;
  Object.defineProperty(w, 'output', {get: () => w._output});
  Object.defineProperty(w, 'frameGeometry', {
    get: () => Object.assign({_copy: true}, w._geometry),
    set: (g) => {
      if (w._ignoreCopies && g._copy) return;  // a KWin that doesn't take the gadget back
      w._geometry = {x: g.x, y: g.y, width: g.width, height: g.height};
      const cx = g.x + g.width / 2, cy = g.y + g.height / 2;
      for (const o of w._outputs) {
        const r = o.geometry;
        if (cx >= r.x && cx < r.x + r.width && cy >= r.y && cy < r.y + r.height) w._output = o;
      }
    },
  });
  return w;
}
function run(request, outputs, windows) {
  for (const w of windows) w._outputs = outputs;
  const context = {workspace: workspaceOf(outputs, windows)};
  vm.runInNewContext('var request=' + JSON.stringify(request) + body, context);
  return JSON.parse(JSON.stringify(context.result));
}
function rel(w) {
  return {output: w._output.name, x: w._geometry.x - w._output.geometry.x, y: w._geometry.y - w._output.geometry.y,
          width: w._geometry.width, height: w._geometry.height};
}

const dp = output('DP-2', 0, 226, 1920, 1080), hdmi = output('HDMI-A-1', 1920, 0, 3072, 1728);
const id1 = '{0b6e8a52-3c1f-4a9e-9d1e-5f2a7c3b9e01}', id2 = '{f00dcafe-0000-4000-8000-123456789abc}';

// A list: managed normal windows, dialogs and utilities on an output, placed from its top left.
{
  const windows = [window(id1, hdmi, 200.4, 100, 1000, 700), window('{dock}', hdmi, 0, 0, 10, 10, {normalWindow: false, dock: true}),
                   window('{gone}', hdmi, 0, 0, 10, 10, {deleted: true}), window('{popup}', hdmi, 0, 0, 10, 10, {managed: false}),
                   window(id2, dp, 5, 6, 300, 200, {normalWindow: false, dialog: true})];
  const result = run({}, [dp, hdmi], windows);
  assert.deepStrictEqual(result.windows, [
    {id: id1, output: 'HDMI-A-1', x: 200, y: 100, width: 1000, height: 700, full_screen: false, maximize: 0, tiled: false},
    {id: id2, output: 'DP-2', x: 5, y: 6, width: 300, height: 200, full_screen: false, maximize: 0, tiled: false}]);
  assert.deepStrictEqual(result.moved, []);
}

// A move: back onto DP-2 at its place there, only while it's where it was read.
{
  const w1 = window(id1, hdmi, 200, 100, 1000, 700), w2 = window(id2, hdmi, 50, 50, 400, 300);
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 200, y: 100, width: 1000, height: 700}, to: {output: 'DP-2', x: 300, y: 150, width: 1000, height: 700}},
    {id: id2, from: {output: 'HDMI-A-1', x: 900, y: 50, width: 400, height: 300}, to: {output: 'DP-2', x: 0, y: 0, width: 400, height: 300}},
    {id: '{missing}', from: {output: 'HDMI-A-1', x: 0, y: 0, width: 1, height: 1}, to: {output: 'DP-2', x: 0, y: 0, width: 1, height: 1}},
  ]}, [dp, hdmi], [w1, w2]);
  assert.deepStrictEqual(result.moved, [id1]);
  assert.deepStrictEqual(result.skipped, [id2, '{missing}']);
  assert.deepStrictEqual(rel(w1), {output: 'DP-2', x: 300, y: 150, width: 1000, height: 700});
  assert.deepStrictEqual(rel(w2), {output: 'HDMI-A-1', x: 50, y: 50, width: 400, height: 300}, 'moved by its user: left alone');
}

// A maximised window is sent to the output (KWin fits it there); an output that isn't there, or a
// window that can't move between outputs, is skipped.
{
  const max = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3});
  const fixed = window(id2, hdmi, 10, 10, 100, 100, {moveableAcrossScreens: false});
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
    {id: id2, from: {output: 'HDMI-A-1', x: 10, y: 10, width: 100, height: 100}, to: {output: 'DP-2', x: 10, y: 10, width: 100, height: 100}},
  ]}, [dp, hdmi], [max, fixed]);
  assert.deepStrictEqual(result.moved, [id1]);
  assert.strictEqual(max._output, dp);
  assert.deepStrictEqual(result.skipped, [id2]);
  const gone = run({moves: [
    {id: id1, from: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080, maximize: 3}, to: {output: 'DP-9', x: 0, y: 0, width: 10, height: 10}},
  ]}, [dp, hdmi], [max]);
  assert.deepStrictEqual(gone.skipped, [id1]);
}

// A KWin that doesn't take the geometry back as read is given a plain one.
{
  const w1 = window(id1, hdmi, 200, 100, 1000, 700, {ignoreCopies: true});
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 200, y: 100, width: 1000, height: 700}, to: {output: 'DP-2', x: 300, y: 150, width: 1000, height: 700}},
  ]}, [dp, hdmi], [w1]);
  assert.deepStrictEqual(result.moved, [id1]);
  assert.deepStrictEqual(rel(w1), {output: 'DP-2', x: 300, y: 150, width: 1000, height: 700});
}
// Sol S2: sending a maximised window to its output carries its transients along. One whose dialog
// isn't going back with it (moved by its user) isn't sent; one whose dialog is goes, and the
// dialog lands at its own place.
{
  const parent = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3});
  const dialog = window(id2, hdmi, 900, 400, 300, 200, {normalWindow: false, dialog: true, transientFor: parent});
  const alone = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [parent, dialog]);
  assert.deepStrictEqual(alone.skipped, [id1]);
  assert.strictEqual(parent._output, hdmi);
  assert.deepStrictEqual(rel(dialog), {output: 'HDMI-A-1', x: 900, y: 400, width: 300, height: 200}, 'the dialog stays put');
  const both = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
    {id: id2, from: {output: 'HDMI-A-1', x: 900, y: 400, width: 300, height: 200}, to: {output: 'DP-2', x: 40, y: 50, width: 300, height: 200}},
  ]}, [dp, hdmi], [parent, dialog]);
  assert.deepStrictEqual(both.moved.sort(), [id1, id2].sort());
  assert.strictEqual(parent._output, dp);
  assert.deepStrictEqual(rel(dialog), {output: 'DP-2', x: 40, y: 50, width: 300, height: 200});
  // Listed after its parent too.
  const p2 = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3});
  const d2 = window(id2, hdmi, 900, 400, 300, 200, {normalWindow: false, dialog: true, transientFor: p2});
  const reversed = run({moves: [
    {id: id2, from: {output: 'HDMI-A-1', x: 900, y: 400, width: 300, height: 200}, to: {output: 'DP-2', x: 40, y: 50, width: 300, height: 200}},
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [d2, p2]);
  assert.deepStrictEqual(reversed.moved.sort(), [id1, id2].sort());
  assert.deepStrictEqual(rel(d2), {output: 'DP-2', x: 40, y: 50, width: 300, height: 200});
}

// Sol S2 (round 2): an Xwayland group dialog is carried along though its transientFor is null.
{
  const parent = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3, pid: 7});
  const group = window(id2, hdmi, 900, 400, 300, 200, {normalWindow: false, dialog: true, transient: true, pid: 7});
  parent._groupTransients = [group];
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [parent, group]);
  assert.deepStrictEqual(result.skipped, [id1]);
  assert.deepStrictEqual(rel(group), {output: 'HDMI-A-1', x: 900, y: 400, width: 300, height: 200}, 'the group dialog stays put');
}

// Sol S2 (round 3): an X11 group can span processes, and scripts can't read it: a group dialog of
// another process could be carried along too, so the parent isn't sent.
{
  const parent = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3, pid: 7});
  const group = window(id2, hdmi, 900, 400, 300, 200, {normalWindow: false, dialog: true, transient: true, pid: 9});
  parent._groupTransients = [group];
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 3}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [parent, group]);
  assert.deepStrictEqual(result.skipped, [id1]);
  assert.deepStrictEqual(rel(group), {output: 'HDMI-A-1', x: 900, y: 400, width: 300, height: 200}, 'the group dialog stays put');
}

// Its state is checked too: one maximised since it was read is its user's.
{
  const w1 = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3});
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, maximize: 0}, to: {output: 'DP-2', x: 0, y: 0, width: 800, height: 600}},
  ]}, [dp, hdmi], [w1]);
  assert.deepStrictEqual(result.skipped, [id1]);
  assert.strictEqual(w1._output, hdmi);
}

// Sol S1 (round 4): a maximised window made full-screen with the same frame (no panel space on its
// output) is its user's: each part of its state is checked against the read.
{
  const w1 = window(id1, hdmi, 0, 0, 3072, 1728, {maximizeMode: 3, fullScreen: true});
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, full_screen: false, maximize: 3, tiled: false},
     to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [w1]);
  assert.deepStrictEqual(result.skipped, [id1]);
  assert.strictEqual(w1._output, hdmi);
}

// Sol S3: a full-screen window isn't moveable within its screen, but moves across screens.
{
  const full = window(id1, hdmi, 0, 0, 3072, 1728, {fullScreen: true, moveable: false});
  const result = run({moves: [
    {id: id1, from: {output: 'HDMI-A-1', x: 0, y: 0, width: 3072, height: 1728, full_screen: true}, to: {output: 'DP-2', x: 0, y: 0, width: 1920, height: 1080}},
  ]}, [dp, hdmi], [full]);
  assert.deepStrictEqual(result.moved, [id1]);
  assert.strictEqual(full._output, dp);
}
console.log('Frametop KWin window script: passed');
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--node', default='node')
    parser.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[4])
    args = parser.parse_args()
    header = (args.repo / 'src/platform/linux/frametop_kwin_windows.h').read_text()
    body = re.search(r'R"JS\((.*?)\)JS"', header, re.S).group(1)
    body = body[:body.index('callDBus(')]
    subprocess.run([args.node, '-e', JS.replace('BODY', json.dumps(body))], check=True)


if __name__ == '__main__':
    main()
