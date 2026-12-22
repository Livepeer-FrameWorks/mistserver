import test from 'node:test';
import assert from 'node:assert/strict';
import { loadModule } from './helpers/module_loader.js';

const MARKUP = '<img src=x onerror=alert(1)>';

function fakeDocument() {
  return {
    createElement(tag) {
      return {
        tag, children: [],
        appendChild(child) { this.children.push(child); return child; },
        setAttribute() {},
        set innerHTML(_value) { throw new Error('untrusted text was parsed as HTML'); }
      };
    },
    createTextNode(text) { return { text }; }
  };
}

test('values from streams, clients and remote servers are set as text', () => {
  const ctx = loadModule('modules/core/dom_helpers.js', { document: fakeDocument() });
  const node = ctx.document.createElement('div');
  ctx.setText(node, MARKUP);
  assert.equal(node.textContent, MARKUP);
  ctx.setText(node, null);
  assert.equal(node.textContent, '');
});

test('a stream name is built from text, also after the wildcard', () => {
  const ctx = loadModule('modules/core/dom_helpers.js', { document: fakeDocument(), Node: class {} });
  const wildcard = ctx.streamNameNodes('live+' + MARKUP, true);
  assert.equal(wildcard[0].children[0].text, 'live+');
  assert.equal(wildcard[1], MARKUP);
  const unconfigured = ctx.streamNameNodes('live+' + MARKUP, false);
  assert.equal(unconfigured[0].children[0].text, 'live+' + MARKUP);
  assert.equal(ctx.streamNameNodes('plain', true)[0], 'plain');
});
