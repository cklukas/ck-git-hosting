// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT
//
// Runs the search of built sites the way a browser would, with Node.js and
// nothing else: the script is taken out of a built page, the index is read
// from the built files. See tests/integration/docs_search.sh.
//
//   node docs_search_test.mjs coverage SITE...   every word of every page
//       must find that page; prints the index's size and the time a first
//       result takes
//   node docs_search_test.mjs cases SITE         the fixture of the shell test

import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';

const failures = [];
const check = (condition, message) => { if (!condition) failures.push(message); };
const plain = parts => parts.map(part => part[0]).join('');
const marks = parts => parts.filter(part => part[1]).map(part => part[0]);

// ---- the site --------------------------------------------------------------

function pagesOf(site) {
  const found = [];
  for (const entry of fs.readdirSync(site, {recursive: true, withFileTypes: true})) {
    if (entry.isFile() && entry.name.endsWith('.html')) found.push(path.relative(site, path.join(entry.parentPath ?? entry.path, entry.name)));
  }
  return found.sort();
}

const unescape = text => text.replace(/&(lt|gt|quot|#39|amp);/g, (_, name) => ({lt: '<', gt: '>', quot: '"', '#39': "'", amp: '&'}[name]));

// The scripts of a page, and what it loads of its index.
function openSearch(site, page) {
  const html = fs.readFileSync(path.join(site, page), 'utf8');
  const scripts = [...html.matchAll(/<script>([\s\S]*?)<\/script>/g)].map(match => match[1]).filter(text => text.includes('ckdocsSearch'));
  if (scripts.length === 0) return null;
  const window = {};
  const context = vm.createContext({window, document: {getElementById: () => null}});
  for (const script of scripts) vm.runInContext(script, context);
  const index = path.join(site, path.dirname(page), unescape(/data-index="([^"]*)"/.exec(html)[1]));
  const loads = [];
  const load = part => {
    const file = path.join(path.dirname(index), part);
    let text;
    try { text = fs.readFileSync(file, 'utf8'); } catch (error) { return Promise.reject(error); }
    loads.push([part, Buffer.byteLength(text)]);
    // Read as data and run as a script, a part says the same.
    const data = JSON.parse(text.slice(text.indexOf('(') + 1, text.lastIndexOf(')')));
    let received;
    vm.runInNewContext(text, {ckdocsSearch: value => { received = value; }});
    check(JSON.stringify(received) === JSON.stringify(data), `${part}: the two ways to load it differ`);
    check(data[0] === path.basename(part, '.js'), `${part}: carries the name '${data[0]}'`);
    return Promise.resolve(data[1]);
  };
  return {engine: window.ckdocsSearchEngine(load), load, loads, index};
}

async function resultsFor(engine, query, limit = 1e6) {
  const answer = await engine.find(query);
  return {...answer, hits: await answer.page(0, limit)};
}
const urls = result => [...new Set(result.hits.map(hit => hit.url.replace(/#.*/, '')))];

// ---- every word finds its page ---------------------------------------------

async function coverage(site) {
  const pages = pagesOf(site).filter(page => !/(^|\/)(site-index|404)\.html$/.test(page) && !/(^|\/)tags\//.test(page));
  const groups = new Map();  // one index per language and site
  for (const page of pages) {
    const html = fs.readFileSync(path.join(site, page), 'utf8');
    const index = /data-index="([^"]*)"/.exec(html);
    if (!index) continue;
    const directory = path.dirname(path.join(path.dirname(page), index[1]));
    if (!groups.has(directory)) groups.set(directory, []);
    groups.get(directory).push([page, html]);
  }
  check(groups.size > 0, `${site}: no page has a search`);
  for (const [directory, members] of groups) {
    const {engine, load} = openSearch(site, members[0][0]);
    const contents = await load('index.js'), addresses = [];
    for (const first of contents.pages.keys()) addresses.push(...(await load(`${contents.id}/d${first}.js`)).map(page => page[1]));
    const root = path.dirname(directory);
    const wanted = new Map();
    let occurrences = 0;
    for (const [page, html] of members) {
      const start = html.indexOf('<article'), end = html.lastIndexOf('</article>');
      const text = unescape(html.slice(start, end)
          .replace(/<annotation[\s\S]*?<\/annotation>/g, ' ').replace(/<p class="byline">[\s\S]*?<\/p>/g, ' ')
          .replace(/<(sup class="footnote-ref|span class="line-number|a class="footnote-backref)[\s\S]*?<\/(sup|span|a)>/g, ' ')
          .replace(/<\/?(a|abbr|b|code|del|em|i|ins|kbd|mark|s|small|span|strong|sub|sup|time|u|wbr|mi|mn|mo|mtext|mrow|math|semantics|font)( [^>]*)?>/g, '').replace(/<[^>]*>/g, ' '));
      const url = path.relative(root, page);
      for (const word of new Set(text.match(/[\p{L}\p{N}\p{M}_]+/gu) ?? [])) {
        ++occurrences;
        if (!wanted.has(word)) wanted.set(word, []);
        wanted.get(word).push(url);
      }
    }
    let missed = 0;
    for (const [word, expected] of wanted) {
      const found = new Set((await engine.find(word)).pages.map(number => addresses[number]));
      for (const url of expected) {
        if (found.has(encodeURI(url))) continue;
        if (++missed <= 10) failures.push(`${directory}: '${word}' does not find ${url}`);
      }
    }
    const bytes = fs.readdirSync(path.join(site, directory), {recursive: true, withFileTypes: true}).filter(entry => entry.isFile())
        .map(entry => [entry.name[0], fs.statSync(path.join(entry.parentPath ?? entry.path, entry.name)).size]);
    const sum = letter => bytes.filter(([name]) => !letter || name === letter).reduce((total, [, size]) => total + size, 0);
    // A first query on a page that has loaded nothing yet.
    const times = [], loaded = [];
    for (const query of ['install', 'configuration file', 'serve', 'exampel']) {
      const fresh = openSearch(site, members[0][0]);
      const began = process.hrtime.bigint();
      await resultsFor(fresh.engine, query, 20);
      times.push(Number(process.hrtime.bigint() - began) / 1e6);
      loaded.push(fresh.loads.reduce((total, [, size]) => total + size, 0));
    }
    console.log(`${directory}: ${members.length} pages, ${wanted.size} words at ${occurrences} places, ${missed} not found; ` +
                `index ${(sum() / 1024).toFixed(0)} KiB (words ${(sum('t') / 1024).toFixed(0)}, text ${(sum('d') / 1024).toFixed(0)}, ` +
                `list ${(sum('w') / 1024).toFixed(0)}, contents ${(sum('i') / 1024).toFixed(1)}); a first query loads ` +
                `${loaded.map(size => (size / 1024).toFixed(0)).join('/')} KiB and takes ${times.map(time => time.toFixed(1)).join('/')} ms`);
  }
}

// ---- the fixture -----------------------------------------------------------

async function cases(site) {
  const {engine, loads} = openSearch(site, 'index.html');
  const ask = async (query, limit) => resultsFor(engine, query, limit);
  const first = async query => urls(await ask(query))[0];

  // Where a word stands decides, then how often.
  check(await first('backup') === 'backup.html', `a title counts most: ${await first('backup')}`);
  check(await first('retention') === 'heading.html', 'a heading counts more than text');
  check((await ask('retention')).hits[0].url === 'heading.html#retention', 'a result leads to its heading');
  check(await first('networking') === 'tagged.html', 'a tag counts like a heading');

  // All words of the query, wherever on the page they are; else some.
  let result = await ask('backup verify nightly');
  check(result.all && urls(result).join() === 'backup.html', `a page must hold every word: ${urls(result)}`);
  result = await ask('backup zzzqqq');
  check(!result.all && urls(result)[0] === 'backup.html', 'without such a page, those with some of the words');
  result = await ask('quick brown fox');
  check(urls(result)[0] === 'phrase.html' && urls(result).includes('scattered.html'), `words next to each other come first: ${urls(result)}`);

  // Beginnings, small typing errors, letters inside a word.
  check((await first('retenti')) === 'heading.html', 'the beginning of a word');
  check((await first('retenton')) === 'heading.html' && (await first('retnetion')) === 'heading.html', 'a letter missing or two swapped');
  check((await first('configuratoin')) === 'code.html', 'a longer word with an error');
  check((await ask('qqqqxxxxzzzz')).total === 0, 'nothing similar finds nothing');
  check((await first('leshoot')) === 'heading.html', 'letters inside a word');

  // Identifiers, whole and in parts, however they are written.
  for (const query of ['readTreeFile', 'readtreefile', 'tree file', 'treeFile', 'max_item_count', 'item_count', 'HTTPServer', 'server http', 'sha256', '--site-url', 'site.url', 'C++']) {
    check((await first(query)) === 'code.html', `'${query}' finds the page with the code: ${await first(query)}`);
  }
  check(marks((await ask('treeFile')).hits[0].text).join().includes('readTreeFile'), 'the identifier is marked');

  // Accents, umlauts and languages without spaces.
  for (const query of ['Übersicht', 'ubersicht', 'uebersicht', 'ÜBERSICHT', 'Straße', 'strasse', 'STRASSE', 'cafe', 'Café', 'ÉLÈVE', 'эльф', 'Эльф', 'ειναι', 'Είναι', 'donaudampf']) {
    check((await first(query)) === 'languages.html', `'${query}' finds the page in other languages: ${await first(query)}`);
  }
  for (const query of ['東京', '京都', '東京都', '都', 'サーバ', '設定する', 'ภาษาไทย']) {
    check((await first(query)) === 'languages.html', `'${query}' finds the text without spaces`);
  }
  check((await ask('東京')).hits[0].text.some(([text, on]) => on && text === '東京'), 'and marks it');
  check((await ask('京東')).total === 0, 'characters in another order are another word');

  // What a result shows.
  result = await ask('needle');
  check(/needle/.test(plain(result.hits[0].text)) && plain(result.hits[0].text).length < 230 && plain(result.hits[0].text).startsWith('… '),
        `the excerpt is cut around the match: ${plain(result.hits[0].text)}`);
  check(marks(result.hits[0].text).join() === 'needle', 'which is marked');
  result = await ask('backup');
  check(plain(result.hits[0].text) === 'Keep a second copy.' && plain(result.hits[0].title) === 'Backup', 'a page found by its title shows its description');
  check(result.hits.filter(hit => hit.url.startsWith('backup.html')).length <= 3, 'at most three results of one page');

  // Many pages: all are counted, twenty are read.
  const {engine: fresh, loads: few} = openSearch(site, 'index.html');
  const many = await fresh.find('common');
  check(many.total === 60, `every page with the word counts: ${many.total}`);
  const one = await many.page(0, 20), two = await many.page(20, 20), three = await many.page(40, 20);
  check(new Set([...one, ...two, ...three].map(hit => hit.url)).size === 60, 'more results follow without a repeat');
  check(few.filter(([part]) => part.includes('/t')).length <= 2, `only the parts with the word are read: ${few.map(([part]) => part)}`);

  // Pages that ask to be left out, and queries without a word.
  check((await ask('unfindable')).total === 0, 'a page with search: false or unlisted: true is not found');
  check((await ask('   ')).total === 0 && (await ask('*** ??')).total === 0, 'a query without a word finds nothing');
  check((await ask('"backup" (verify)')).all, 'punctuation in a query is no word');
  check(loads.length === new Set(loads.map(([part]) => part)).size, 'no part is loaded twice');

  // A page left open while the site is published again: the parts it knows
  // are gone, so it reads the table of contents anew.
  check(urls(await resultsFor(staleEngine(site), 'backup'))[0] === 'backup.html', 'a new build under an open page is noticed');
}

// An engine whose first table of contents names a build that is gone.
function staleEngine(site) {
  const html = fs.readFileSync(path.join(site, 'index.html'), 'utf8');
  const real = openSearch(site, 'index.html');
  const window = {};
  const context = vm.createContext({window, document: {getElementById: () => null}});
  for (const match of html.matchAll(/<script>([\s\S]*?)<\/script>/g)) if (match[1].includes('ckdocsSearchEngine')) vm.runInContext(match[1], context);
  let reads = 0;
  return window.ckdocsSearchEngine(async part => {
    if (part !== 'index.js') return real.load(part);
    const data = await real.load(part);
    return ++reads === 1 ? {...data, id: '000000000000'} : data;
  });
}

// ---- the search box ---------------------------------------------------------

// As much of a document as the box uses.
class Node {
  constructor(tag) {
    Object.assign(this, {tag, children: [], attributes: new Map(), listeners: new Map(), hidden: false, className: '', id: '', value: '', text: ''});
    this.classList = {toggle: (name, on) => {
      const names = new Set(this.className.split(' ').filter(Boolean));
      if (on) names.add(name); else names.delete(name);
      this.className = [...names].join(' ');
    }};
  }
  get textContent() { return this.text + this.children.map(child => child.textContent).join(''); }
  set textContent(value) { this.children = []; this.text = value; }
  appendChild(child) { child.parent = this; this.children.push(child); return child; }
  remove() { if (this.parent) this.parent.children = this.parent.children.filter(child => child !== this); }
  setAttribute(name, value) { this.attributes.set(name, value); }
  getAttribute(name) { return this.attributes.get(name) ?? null; }
  removeAttribute(name) { this.attributes.delete(name); }
  addEventListener(name, listener) { this.listeners.set(name, [...(this.listeners.get(name) ?? []), listener]); }
  async send(name, event = {}) {
    event = {preventDefault() { this.prevented = true; }, target: this, key: '', ...event};
    for (const listener of this.listeners.get(name) ?? []) listener(event);
    await new Promise(done => setTimeout(done, 160));
    return event;
  }
  click() {
    this.clicked = true;
    for (let node = this; node; node = node.parent) for (const listener of node.listeners.get('click') ?? []) listener({target: this});
  }
  focus() { Node.focused = this; }
  select() {}
  contains(node) { return node === this || this.children.some(child => child.contains(node)); }
  querySelectorAll(selector) {
    const name = selector.slice(1);
    return this.children.flatMap(child => [...(child.className.split(' ').includes(name) ? [child] : []), ...child.querySelectorAll(selector)]);
  }
  querySelector(selector) { return this.querySelectorAll(selector)[0] ?? null; }
  closest(selector) {
    for (let node = this; node; node = node.parent) if (node.tag === selector || node.className.split(' ').includes(selector.slice(1))) return node;
    return null;
  }
}

async function box(site) {
  const html = fs.readFileSync(path.join(site, 'index.html'), 'utf8');
  const markup = html.slice(html.indexOf('<form class="search"'), html.indexOf('</form>'));
  const stack = [new Node('root')];
  for (const [, closing, tag, rest] of markup.matchAll(/<(\/?)([a-z]+)([^>]*)>/g)) {
    if (closing) { stack.pop(); continue; }
    const node = stack.at(-1).appendChild(new Node(tag));
    for (const [, name, value] of rest.matchAll(/([a-z-]+)(?:="([^"]*)")?/g)) {
      if (name === 'hidden') node.hidden = true;
      else if (name === 'class') node.className = value;
      else if (name === 'id') node.id = value;
      else node.setAttribute(name, unescape(value ?? ''));
    }
    if (tag !== 'input' && !rest.endsWith('/')) stack.push(node);
  }
  const form = stack[0].children[0];
  const all = node => [node, ...node.children.flatMap(all)];
  const input = all(form).find(node => node.id === 'ckdocs-search');
  const [toggle, panel, results, status, more] = ['.search-toggle', '.search-panel', '.search-results', '.search-status', '.search-more'].map(name => form.querySelector(name));
  check(toggle.hidden && panel.hidden, 'without scripting nothing of the box shows');
  check(all(form).some(node => node.tag === 'noscript'), 'but the way to the site index does');
  const page = new Node('document');
  const head = new Node('head');
  // A page opened as a file: parts arrive as scripts.
  const window = {Promise, Map, AbortController};
  head.appendChild = script => {
    Node.prototype.appendChild.call(head, script);
    const file = path.join(site, decodeURI(script.src));
    setTimeout(() => {
      if (!fs.existsSync(file)) return script.onerror();
      vm.runInNewContext(fs.readFileSync(file, 'utf8'), {ckdocsSearch: window.ckdocsSearch});
      script.onload();
    }, 1);
  };
  Object.assign(page, {head, getElementById: id => id === 'ckdocs-search' ? input : null, createElement: tag => new Node(tag),
                       createTextNode: text => Object.assign(new Node(''), {text})});
  const context = vm.createContext({window, document: page, AbortController, setTimeout, clearTimeout, location: {protocol: 'file:'}});
  for (const match of html.matchAll(/<script>([\s\S]*?)<\/script>/g)) if (match[1].includes('ckdocsSearch')) vm.runInContext(match[1], context);

  check(!toggle.hidden, 'the script reveals the button');
  await page.send('keydown', {key: 'k', ctrlKey: true});
  check(!panel.hidden && Node.focused === input && toggle.getAttribute('aria-expanded') === 'true', 'Ctrl+K opens the panel');
  const type = async text => { input.value = text; await input.send('input'); await new Promise(done => setTimeout(done, 200)); };
  await type('common');
  const options = () => results.querySelectorAll('.search-result');
  check(options().length >= 20 && options().length < 60 && !more.hidden && status.textContent === '60 pages', `the first results and their number: ${options().length}, '${status.textContent}'`);
  check(input.getAttribute('aria-expanded') === 'true' && options().every(option => option.getAttribute('role') === 'option'), 'as a list box');
  await input.send('keydown', {key: 'ArrowDown'});
  check(input.getAttribute('aria-activedescendant') === options()[0].id && options()[0].getAttribute('aria-selected') === 'true', 'the arrow key chooses');
  await input.send('keydown', {key: 'ArrowUp'});
  check(input.getAttribute('aria-activedescendant') === options().at(-1).id, 'and goes round');
  const before = options().length;
  await input.send('keydown', {key: 'ArrowDown'});
  check(options().length > before && input.getAttribute('aria-activedescendant') === options()[before].id, 'past the last one more follow');
  await more.send('click');
  check(options().length === 60 && more.hidden, `until all are there: ${options().length}`);
  await input.send('keydown', {key: 'Enter'});
  check(options().some(option => option.clicked) && panel.hidden, 'Enter opens the chosen one and closes the panel');
  await toggle.send('click');
  await type('qqqqxxxxzzzz');
  check(results.hidden && status.textContent === 'No matching pages', `nothing found is said: '${status.textContent}'`);
  await type('');
  check(status.textContent === '' && results.hidden, 'an empty query says nothing');
  await page.send('keydown', {key: 'Escape'});
  check(panel.hidden && Node.focused === toggle, 'Escape closes and returns to the button');
}

const [mode, ...sites] = process.argv.slice(2);
if (mode === 'coverage') for (const site of sites) await coverage(site);
else if (mode === 'cases') { await cases(sites[0]); await box(sites[0]); }
else { console.error('usage: docs_search_test.mjs coverage|cases SITE...'); process.exit(2); }
for (const failure of failures) console.error(`FAIL: ${failure}`);
process.exit(failures.length ? 1 : 0);
