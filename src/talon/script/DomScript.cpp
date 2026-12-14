// The JavaScript half of the DOM: Node, Element, Document, events, timers,
// window, location, URL, storage. Built on the natives in DomBindings.cpp.

namespace talon::script {

extern const char* kDomScript;

const char* kDomScript = R"JS(
(() => {
'use strict';
const N = globalThis.__native;
delete globalThis.__native;
const g = globalThis;
const H = Symbol('node');
const LISTENERS = Symbol('listeners');
const HANDLERS = Symbol('handlers');
const hidden = (o, k, v) => Object.defineProperty(o, k, { value: v, writable: true, configurable: true });
const report = e => console.error(e instanceof Error ? e.name + ': ' + e.message : 'Uncaught ' + __inspect(e));

// ---------------------------------------------------------------- wrappers
const cache = new Map(); // node handle -> wrapper (the same object every time)
function wrap(h) {
  if (!h) return null;
  let w = cache.get(h);
  if (w) return w;
  const type = N.nodeType(h);
  const cls = type === 1 ? HTMLElement : type === 3 ? Text : type === 8 ? Comment : type === 9 ? Document : type === 11 ? DocumentFragment : Node;
  w = Object.create(cls.prototype);
  hidden(w, H, h);
  cache.set(h, w);
  return w;
}
function handle(n) {
  if (n === null || n === undefined) return 0;
  if (!(n instanceof Node)) throw new TypeError("parameter is not of type 'Node'");
  return n[H];
}
// append('text', node...): strings become text nodes.
const nodeHandles = args => args.map(a => a instanceof Node ? a[H] : N.create('text', String(a)));
const list = handles => handles.map(wrap);
const nodeList = handles => {
  const items = list(handles);
  hidden(items, 'item', i => items[i] ?? null);
  return items;
};

// ------------------------------------------------------------------ events
class Event {
  constructor(type, init = {}) {
    if (arguments.length === 0) throw new TypeError("Failed to construct 'Event': 1 argument required");
    this.type = String(type);
    this.bubbles = !!init.bubbles;
    this.cancelable = !!init.cancelable;
    this.composed = !!init.composed;
    this.defaultPrevented = false;
    this.target = null;
    this.currentTarget = null;
    this.eventPhase = 0;
    this.isTrusted = false;
    this.timeStamp = performance.now();
    hidden(this, '_stop', false);
    hidden(this, '_stopNow', false);
  }
  preventDefault() { if (this.cancelable) this.defaultPrevented = true; }
  stopPropagation() { this._stop = true; }
  stopImmediatePropagation() { this._stop = true; this._stopNow = true; }
  composedPath() { return this._path || []; }
  get srcElement() { return this.target; }
  get returnValue() { return !this.defaultPrevented; }
  set returnValue(v) { if (!v) this.preventDefault(); }
  get cancelBubble() { return this._stop; }
  set cancelBubble(v) { if (v) this._stop = true; }
}
Event.NONE = 0; Event.CAPTURING_PHASE = 1; Event.AT_TARGET = 2; Event.BUBBLING_PHASE = 3;
const eventClass = (name, fields, base = Event) => {
  const cls = class extends base {
    constructor(type, init = {}) {
      super(type, init);
      for (const [k, d] of Object.entries(fields)) this[k] = init[k] ?? d;
    }
  };
  Object.defineProperty(cls, 'name', { value: name });
  g[name] = cls;
  return cls;
};
const UIEvent = eventClass('UIEvent', { detail: 0, view: null });
const mouseFields = { screenX: 0, screenY: 0, clientX: 0, clientY: 0, pageX: 0, pageY: 0, offsetX: 0, offsetY: 0, button: 0, buttons: 0,
  ctrlKey: false, shiftKey: false, altKey: false, metaKey: false, relatedTarget: null };
const MouseEvent = eventClass('MouseEvent', mouseFields, UIEvent);
eventClass('PointerEvent', { pointerId: 1, pointerType: 'mouse', isPrimary: true, width: 1, height: 1, pressure: 0 }, MouseEvent);
eventClass('WheelEvent', { deltaX: 0, deltaY: 0, deltaZ: 0, deltaMode: 0 }, MouseEvent);
eventClass('KeyboardEvent', { key: '', code: '', keyCode: 0, which: 0, charCode: 0, location: 0, repeat: false, isComposing: false,
  ctrlKey: false, shiftKey: false, altKey: false, metaKey: false }, UIEvent);
eventClass('FocusEvent', { relatedTarget: null }, UIEvent);
eventClass('InputEvent', { data: null, inputType: '', isComposing: false }, UIEvent);
eventClass('CustomEvent', { detail: null });
eventClass('SubmitEvent', { submitter: null });
eventClass('ProgressEvent', { lengthComputable: false, loaded: 0, total: 0 });
eventClass('ErrorEvent', { message: '', filename: '', lineno: 0, colno: 0, error: null });
eventClass('PopStateEvent', { state: null });
eventClass('HashChangeEvent', { oldURL: '', newURL: '' });
eventClass('MessageEvent', { data: null, origin: '', lastEventId: '', source: null, ports: [] });
eventClass('StorageEvent', { key: null, oldValue: null, newValue: null, url: '', storageArea: null });
eventClass('AnimationEvent', { animationName: '', elapsedTime: 0, pseudoElement: '' });
eventClass('TransitionEvent', { propertyName: '', elapsedTime: 0, pseudoElement: '' });
g.Event = Event;

class EventTarget {
  addEventListener(type, callback, options) {
    if (!callback) return;
    const capture = typeof options === 'boolean' ? options : !!(options && options.capture);
    const once = !!(options && options.once);
    if (!this[LISTENERS]) hidden(this, LISTENERS, new Map());
    let entries = this[LISTENERS].get(type);
    if (!entries) this[LISTENERS].set(type, entries = []);
    if (entries.some(l => l.callback === callback && l.capture === capture)) return;
    entries.push({ callback, capture, once });
    if (options && options.signal) options.signal.addEventListener('abort', () => this.removeEventListener(type, callback, options));
  }
  removeEventListener(type, callback, options) {
    const capture = typeof options === 'boolean' ? options : !!(options && options.capture);
    const entries = this[LISTENERS] && this[LISTENERS].get(type);
    if (!entries) return;
    const i = entries.findIndex(l => l.callback === callback && l.capture === capture);
    if (i >= 0) entries.splice(i, 1);
  }
  dispatchEvent(event) {
    if (!(event instanceof Event)) throw new TypeError("parameter 1 is not of type 'Event'");
    return dispatch(this, event);
  }
}
g.EventTarget = EventTarget;

// The on<event> handler of a target: a property, or an inline attribute.
function handlerOf(target, type) {
  const own = target[HANDLERS] && target[HANDLERS].get(type);
  if (own !== undefined) return own;
  if (target instanceof Element) {
    const code = N.getAttr(target[H], 'on' + type);
    if (code !== null) {
      try {
        const fn = new Function('event', code);
        if (!target[HANDLERS]) hidden(target, HANDLERS, new Map());
        target[HANDLERS].set(type, fn);
        return fn;
      } catch (e) { report(e); }
    }
  }
  return null;
}

function invoke(target, event, phase) {
  const entries = target[LISTENERS] && target[LISTENERS].get(event.type);
  event.currentTarget = target;
  event.eventPhase = phase;
  for (const l of entries ? [...entries] : []) {
    if ((phase === 1 && !l.capture) || (phase === 3 && l.capture)) continue;
    if (l.once) target.removeEventListener(event.type, l.callback, l.capture);
    try {
      if (typeof l.callback === 'function') l.callback.call(target, event);
      else if (l.callback && typeof l.callback.handleEvent === 'function') l.callback.handleEvent(event);
    } catch (e) { report(e); }
    if (event._stopNow) return;
  }
  if (phase !== 1) {
    const fn = handlerOf(target, event.type);
    if (typeof fn === 'function') {
      try {
        const result = fn.call(target, event);
        if (result === false) event.preventDefault();
      } catch (e) { report(e); }
    }
  }
}

function dispatch(target, event) {
  const path = [target];
  if (target instanceof Node) {
    for (let p = target.parentNode; p; p = p.parentNode) path.push(p);
    if (path[path.length - 1] instanceof Document) path.push(g);
  }
  event.target = target;
  hidden(event, '_path', path);
  for (let i = path.length - 1; i > 0 && !event._stop; --i) invoke(path[i], event, 1);
  if (!event._stop) invoke(target, event, 2);
  if (event.bubbles)
    for (let i = 1; i < path.length && !event._stop; ++i) invoke(path[i], event, 3);
  event.currentTarget = null;
  event.eventPhase = 0;
  return !event.defaultPrevented;
}

const eventNames = ['click', 'dblclick', 'mousedown', 'mouseup', 'mousemove', 'mouseover', 'mouseout', 'mouseenter', 'mouseleave', 'contextmenu',
  'keydown', 'keyup', 'keypress', 'input', 'change', 'submit', 'reset', 'focus', 'blur', 'focusin', 'focusout', 'load', 'error', 'abort',
  'scroll', 'resize', 'wheel', 'select', 'invalid', 'toggle', 'pointerdown', 'pointerup', 'pointermove', 'pointerover', 'pointerout',
  'pointerenter', 'pointerleave', 'touchstart', 'touchend', 'touchmove', 'animationend', 'transitionend', 'beforeunload', 'unload',
  'hashchange', 'popstate', 'message', 'storage', 'online', 'offline', 'pageshow', 'pagehide', 'readystatechange', 'DOMContentLoaded'];
function defineHandlers(proto) {
  for (const type of eventNames) {
    Object.defineProperty(proto, 'on' + type.toLowerCase(), {
      get() { return handlerOf(this, type); },
      set(fn) {
        if (!this[HANDLERS]) hidden(this, HANDLERS, new Map());
        this[HANDLERS].set(type, typeof fn === 'function' ? fn : null);
      },
      configurable: true,
    });
  }
}

// ------------------------------------------------------------------- nodes
class Node extends EventTarget {
  get nodeType() { return N.nodeType(this[H]); }
  get nodeName() {
    switch (this.nodeType) {
      case 1: return N.tag(this[H]).toUpperCase();
      case 3: return '#text';
      case 8: return '#comment';
      case 9: return '#document';
      case 11: return '#document-fragment';
      default: return N.tag(this[H]);
    }
  }
  get parentNode() { return wrap(N.parent(this[H])); }
  get parentElement() { const p = this.parentNode; return p instanceof Element ? p : null; }
  get childNodes() { return nodeList(N.children(this[H], false)); }
  get firstChild() { const c = N.children(this[H], false); return c.length ? wrap(c[0]) : null; }
  get lastChild() { const c = N.children(this[H], false); return c.length ? wrap(c[c.length - 1]) : null; }
  get nextSibling() { return wrap(N.sibling(this[H], 1, false)); }
  get previousSibling() { return wrap(N.sibling(this[H], -1, false)); }
  get ownerDocument() { return this.nodeType === 9 ? null : document; }
  get isConnected() { for (let p = this; p; p = p.parentNode) if (p.nodeType === 9) return true; return false; }
  get textContent() { return this.nodeType === 9 ? null : N.text(this[H]); }
  set textContent(v) { N.setText(this[H], v === null || v === undefined ? '' : String(v)); }
  get nodeValue() { return this.nodeType === 3 || this.nodeType === 8 ? N.text(this[H]) : null; }
  set nodeValue(v) { if (this.nodeType === 3 || this.nodeType === 8) N.setText(this[H], String(v)); }
  get baseURI() { return N.page('url'); }
  appendChild(child) { N.insert(this[H], handle(child), 0); return child; }
  insertBefore(child, ref) { N.insert(this[H], handle(child), handle(ref)); return child; }
  removeChild(child) {
    if (!child || child.parentNode !== this) throw new DOMException('The node to be removed is not a child of this node.', 'NotFoundError');
    N.remove(child[H]);
    return child;
  }
  replaceChild(replacement, old) {
    if (!old || old.parentNode !== this) throw new DOMException('The node to be replaced is not a child of this node.', 'NotFoundError');
    N.insert(this[H], handle(replacement), old[H]);
    N.remove(old[H]);
    return old;
  }
  cloneNode(deep = false) { return wrap(N.clone(this[H], !!deep)); }
  contains(other) { for (let p = other; p; p = p.parentNode) if (p === this) return true; return false; }
  hasChildNodes() { return N.children(this[H], false).length > 0; }
  getRootNode() { let n = this; while (n.parentNode) n = n.parentNode; return n; }
  isSameNode(other) { return this === other; }
  isEqualNode(other) { return other instanceof Node && N.html(this[H], true) === N.html(other[H], true); }
  compareDocumentPosition(other) {
    if (this === other) return 0;
    if (this.contains(other)) return 20;
    if (other.contains(this)) return 10;
    const all = N.query(N.page('document'), '*', false);
    return all.indexOf(other[H]) > all.indexOf(this[H]) ? 4 : 2;
  }
  normalize() {}
  __describe() { return this.nodeType === 1 ? '<' + N.tag(this[H]) + '>' : this.nodeName; }
  // ParentNode
  get children() { return nodeList(N.children(this[H], true)); }
  get childElementCount() { return N.children(this[H], true).length; }
  get firstElementChild() { const c = N.children(this[H], true); return c.length ? wrap(c[0]) : null; }
  get lastElementChild() { const c = N.children(this[H], true); return c.length ? wrap(c[c.length - 1]) : null; }
  querySelector(s) { const r = N.query(this[H], String(s), true); return r.length ? wrap(r[0]) : null; }
  querySelectorAll(s) { return nodeList(N.query(this[H], String(s), false)); }
  getElementsByTagName(tag) { return nodeList(N.query(this[H], String(tag).toLowerCase() === '*' ? '*' : String(tag), false)); }
  getElementsByClassName(names) {
    const classes = String(names).trim().split(/\s+/).filter(Boolean);
    return classes.length ? nodeList(N.query(this[H], classes.map(c => '.' + CSS.escape(c)).join(''), false)) : nodeList([]);
  }
  append(...nodes) { for (const h of nodeHandles(nodes)) N.insert(this[H], h, 0); }
  prepend(...nodes) {
    const first = N.children(this[H], false)[0] || 0;
    for (const h of nodeHandles(nodes)) N.insert(this[H], h, first);
  }
  replaceChildren(...nodes) {
    for (const c of N.children(this[H], false)) N.remove(c);
    this.append(...nodes);
  }
  // ChildNode
  remove() { N.remove(this[H]); }
  before(...nodes) { const p = N.parent(this[H]); if (p) for (const h of nodeHandles(nodes)) N.insert(p, h, this[H]); }
  after(...nodes) {
    const p = N.parent(this[H]);
    if (!p) return;
    const next = N.sibling(this[H], 1, false);
    for (const h of nodeHandles(nodes)) N.insert(p, h, next);
  }
  replaceWith(...nodes) {
    const p = N.parent(this[H]);
    if (!p) return;
    for (const h of nodeHandles(nodes)) N.insert(p, h, this[H]);
    N.remove(this[H]);
  }
  get nextElementSibling() { return wrap(N.sibling(this[H], 1, true)); }
  get previousElementSibling() { return wrap(N.sibling(this[H], -1, true)); }
}
Object.assign(Node, { ELEMENT_NODE: 1, ATTRIBUTE_NODE: 2, TEXT_NODE: 3, COMMENT_NODE: 8, DOCUMENT_NODE: 9, DOCUMENT_TYPE_NODE: 10,
  DOCUMENT_FRAGMENT_NODE: 11, DOCUMENT_POSITION_DISCONNECTED: 1, DOCUMENT_POSITION_PRECEDING: 2, DOCUMENT_POSITION_FOLLOWING: 4,
  DOCUMENT_POSITION_CONTAINS: 8, DOCUMENT_POSITION_CONTAINED_BY: 16 });

class CharacterData extends Node {
  get data() { return N.text(this[H]); }
  set data(v) { N.setText(this[H], String(v)); }
  get length() { return N.text(this[H]).length; }
  appendData(s) { this.data += s; }
}
class Text extends CharacterData {
  get wholeText() { return this.data; }
  splitText(offset) {
    const rest = document.createTextNode(this.data.slice(offset));
    this.data = this.data.slice(0, offset);
    this.after(rest);
    return rest;
  }
}
class Comment extends CharacterData {}
class DocumentFragment extends Node {
  getElementById(id) { return wrap(N.byId(this[H], String(id))); }
}

// --- style, classList, dataset ---
const kebab = name => name === 'cssFloat' ? 'float' : name.startsWith('--') ? name
  : name.replace(/[A-Z]/g, c => '-' + c.toLowerCase()).replace(/^(webkit|moz|ms)-/, '-$1-');
function parseStyle(text) {
  const out = [];
  let depth = 0, quote = '', start = 0;
  text = text || '';
  for (let i = 0; i <= text.length; ++i) {
    const c = text[i];
    if (quote) { if (c === quote) quote = ''; continue; }
    if (c === '"' || c === "'") quote = c;
    else if (c === '(') ++depth;
    else if (c === ')') --depth;
    else if ((c === ';' || i === text.length) && depth <= 0) {
      const part = text.slice(start, i);
      const colon = part.indexOf(':');
      if (colon > 0) {
        let value = part.slice(colon + 1).trim();
        const important = /!\s*important$/i.test(value);
        if (important) value = value.replace(/!\s*important$/i, '').trim();
        out.push([part.slice(0, colon).trim().toLowerCase(), value, important]);
      }
      start = i + 1;
    }
  }
  return out;
}
const writeStyle = (h, decls) => N.setAttr(h, 'style', decls.map(([p, v, imp]) => p + ': ' + v + (imp ? ' !important' : '') + ';').join(' '));
function styleOf(el) {
  const h = el[H];
  const target = {
    getPropertyValue: p => { const d = parseStyle(N.getAttr(h, 'style')).filter(x => x[0] === p).pop(); return d ? d[1] : ''; },
    getPropertyPriority: p => { const d = parseStyle(N.getAttr(h, 'style')).filter(x => x[0] === p).pop(); return d && d[2] ? 'important' : ''; },
    setProperty: (p, v, priority) => {
      const decls = parseStyle(N.getAttr(h, 'style')).filter(x => x[0] !== p);
      if (v !== null && v !== undefined && String(v) !== '') decls.push([p, String(v), priority === 'important']);
      writeStyle(h, decls);
    },
    removeProperty: p => {
      const old = target.getPropertyValue(p);
      writeStyle(h, parseStyle(N.getAttr(h, 'style')).filter(x => x[0] !== p));
      return old;
    },
    item: i => (parseStyle(N.getAttr(h, 'style'))[i] || [''])[0],
  };
  return new Proxy(target, {
    get(t, k) {
      if (typeof k === 'symbol' || k in t) return t[k];
      if (k === 'cssText') return N.getAttr(h, 'style') || '';
      if (k === 'length') return parseStyle(N.getAttr(h, 'style')).length;
      if (k === 'parentRule') return null;
      return t.getPropertyValue(kebab(k));
    },
    set(t, k, v) {
      if (k === 'cssText') N.setAttr(h, 'style', String(v));
      else t.setProperty(kebab(String(k)), v === null || v === undefined ? '' : String(v));
      return true;
    },
  });
}
class DOMTokenList {
  constructor(el, attribute) { hidden(this, '_h', el[H]); hidden(this, '_a', attribute); }
  _get() { return (N.getAttr(this._h, this._a) || '').split(/\s+/).filter(Boolean); }
  _set(tokens) { N.setAttr(this._h, this._a, tokens.join(' ')); }
  get length() { return this._get().length; }
  get value() { return N.getAttr(this._h, this._a) || ''; }
  set value(v) { N.setAttr(this._h, this._a, String(v)); }
  item(i) { return this._get()[i] ?? null; }
  contains(t) { return this._get().includes(String(t)); }
  add(...tokens) { const l = this._get(); for (const t of tokens) if (!l.includes(String(t))) l.push(String(t)); this._set(l); }
  remove(...tokens) { this._set(this._get().filter(t => !tokens.map(String).includes(t))); }
  toggle(t, force) {
    t = String(t);
    const has = this.contains(t);
    const want = force === undefined ? !has : !!force;
    if (want && !has) this.add(t); else if (!want && has) this.remove(t);
    return want;
  }
  replace(a, b) { const l = this._get(); const i = l.indexOf(String(a)); if (i < 0) return false; l[i] = String(b); this._set(l); return true; }
  supports() { return true; }
  forEach(fn, self) { this._get().forEach((t, i) => fn.call(self, t, i, this)); }
  entries() { return this._get().entries(); }
  keys() { return this._get().keys(); }
  values() { return this._get().values(); }
  [Symbol.iterator]() { return this._get()[Symbol.iterator](); }
  toString() { return this.value; }
}
g.DOMTokenList = DOMTokenList;
const datasetOf = el => new Proxy({}, {
  get(t, k) {
    if (typeof k === 'symbol') return undefined;
    const v = N.getAttr(el[H], 'data-' + k.replace(/[A-Z]/g, c => '-' + c.toLowerCase()));
    return v === null ? undefined : v;
  },
  set(t, k, v) { N.setAttr(el[H], 'data-' + String(k).replace(/[A-Z]/g, c => '-' + c.toLowerCase()), String(v)); return true; },
  deleteProperty(t, k) { N.removeAttr(el[H], 'data-' + String(k).replace(/[A-Z]/g, c => '-' + c.toLowerCase())); return true; },
  has(t, k) { return typeof k === 'string' && N.getAttr(el[H], 'data-' + k.replace(/[A-Z]/g, c => '-' + c.toLowerCase())) !== null; },
  ownKeys() { return N.attrNames(el[H]).filter(a => a.startsWith('data-')).map(a => a.slice(5).replace(/-([a-z])/g, (m, c) => c.toUpperCase())); },
  getOwnPropertyDescriptor(t, k) {
    const v = this.get(t, k);
    return v === undefined ? undefined : { value: v, enumerable: true, configurable: true, writable: true };
  },
});
const lazy = (obj, key, make) => { const v = make(); hidden(obj, key, v); return v; };

// ---------------------------------------------------------------- elements
class Element extends Node {
  get tagName() { return N.tag(this[H]).toUpperCase(); }
  get localName() { return N.tag(this[H]); }
  get namespaceURI() { return 'http://www.w3.org/1999/xhtml'; }
  get attributes() {
    const items = N.attrNames(this[H]).map(name => ({ name, localName: name, value: N.getAttr(this[H], name), specified: true }));
    hidden(items, 'getNamedItem', n => items.find(a => a.name === String(n).toLowerCase()) || null);
    hidden(items, 'item', i => items[i] || null);
    return items;
  }
  getAttribute(n) { return N.getAttr(this[H], String(n)); }
  setAttribute(n, v) { N.setAttr(this[H], String(n), String(v)); }
  removeAttribute(n) { N.removeAttr(this[H], String(n)); }
  hasAttribute(n) { return N.getAttr(this[H], String(n)) !== null; }
  hasAttributes() { return N.attrNames(this[H]).length > 0; }
  getAttributeNames() { return N.attrNames(this[H]); }
  getAttributeNS(ns, n) { return this.getAttribute(n); }
  setAttributeNS(ns, n, v) { this.setAttribute(n, v); }
  removeAttributeNS(ns, n) { this.removeAttribute(n); }
  toggleAttribute(n, force) {
    const has = this.hasAttribute(n);
    const want = force === undefined ? !has : !!force;
    if (want && !has) this.setAttribute(n, ''); else if (!want && has) this.removeAttribute(n);
    return want;
  }
  matches(s) { return N.matches(this[H], String(s)); }
  webkitMatchesSelector(s) { return this.matches(s); }
  closest(s) { for (let e = this; e instanceof Element; e = e.parentNode) if (e.matches(s)) return e; return null; }
  get id() { return N.getAttr(this[H], 'id') || ''; }
  set id(v) { N.setAttr(this[H], 'id', String(v)); }
  get className() { return N.getAttr(this[H], 'class') || ''; }
  set className(v) { N.setAttr(this[H], 'class', String(v)); }
  get classList() { return lazy(this, 'classList', () => new DOMTokenList(this, 'class')); }
  get innerHTML() { return N.html(this[H], false); }
  set innerHTML(v) { N.setHtml(this[H], 'inner', v === null || v === undefined ? '' : String(v)); }
  get outerHTML() { return N.html(this[H], true); }
  set outerHTML(v) { N.setHtml(this[H], 'outer', String(v)); }
  insertAdjacentHTML(where, html) { N.setHtml(this[H], String(where), String(html)); }
  insertAdjacentText(where, text) { this.insertAdjacentElement(where, document.createTextNode(text)); }
  insertAdjacentElement(where, el) {
    switch (String(where).toLowerCase()) {
      case 'beforebegin': this.before(el); break;
      case 'afterbegin': this.prepend(el); break;
      case 'beforeend': this.append(el); break;
      case 'afterend': this.after(el); break;
      default: throw new DOMException('Invalid position', 'SyntaxError');
    }
    return el;
  }
  getBoundingClientRect() {
    const b = N.box(this[H]) || [0, 0, 0, 0];
    return new DOMRect(b[0], b[1] - N.page('scrollY'), b[2], b[3]);
  }
  getClientRects() { return [this.getBoundingClientRect()]; }
  get offsetWidth() { const b = N.box(this[H]); return b ? Math.round(b[2]) : 0; }
  get offsetHeight() { const b = N.box(this[H]); return b ? Math.round(b[3]) : 0; }
  get offsetTop() { const b = N.box(this[H]); return b ? Math.round(b[1]) : 0; }
  get offsetLeft() { const b = N.box(this[H]); return b ? Math.round(b[0]) : 0; }
  get offsetParent() { return document.body; }
  get clientWidth() { return this.offsetWidth; }
  get clientHeight() { return this.offsetHeight; }
  get scrollWidth() { return this.offsetWidth; }
  get scrollHeight() { return this.offsetHeight; }
  get clientTop() { return 0; }
  get clientLeft() { return 0; }
  get scrollTop() { return 0; }
  set scrollTop(v) {}
  get scrollLeft() { return 0; }
  set scrollLeft(v) {}
  scrollIntoView() { const b = N.box(this[H]); if (b) N.page('scrollTo', b[1]); }
  scroll() {} scrollTo() {} scrollBy() {}
  focus() {} blur() {}
  setPointerCapture() {} releasePointerCapture() {} hasPointerCapture() { return false; }
  requestFullscreen() { return Promise.reject(new DOMException('Fullscreen is not supported', 'NotSupportedError')); }
  animate() { return { finished: Promise.resolve(), cancel() {}, play() {}, pause() {}, finish() {}, onfinish: null }; }
  getAnimations() { return []; }
  attachShadow() { return this; }
  get shadowRoot() { return null; }
}
class HTMLElement extends Element {
  get style() { return lazy(this, 'style', () => styleOf(this)); }
  set style(v) { N.setAttr(this[H], 'style', String(v)); }
  get dataset() { return lazy(this, 'dataset', () => datasetOf(this)); }
  get innerText() { return N.text(this[H]); }
  set innerText(v) { N.setText(this[H], String(v)); }
  get outerText() { return this.innerText; }
  get hidden() { return this.hasAttribute('hidden'); }
  set hidden(v) { this.toggleAttribute('hidden', !!v); }
  get tabIndex() {
    const v = N.getAttr(this[H], 'tabindex');
    return v !== null ? parseInt(v) || 0 : ['a', 'button', 'input', 'select', 'textarea'].includes(this.localName) ? 0 : -1;
  }
  set tabIndex(v) { N.setAttr(this[H], 'tabindex', String(v)); }
  click() {
    if (dispatch(this, new MouseEvent('click', { bubbles: true, cancelable: true }))) {
      if (this.localName === 'a' && this.href) location.href = this.href;
      else if ((this.localName === 'button' && this.type === 'submit') || (this.localName === 'input' && this.type === 'submit')) { const f = this.form; if (f) f.requestSubmit(); }
      else if (this.localName === 'input' && (this.type === 'checkbox' || this.type === 'radio')) this.checked = this.type === 'radio' ? true : !this.checked;
    }
  }
  // Form controls (their state lives in the page).
  get value() {
    const tag = this.localName;
    if (tag === 'input' || tag === 'textarea' || tag === 'select') return N.control(this[H], 'value');
    if (tag === 'option') { const v = N.getAttr(this[H], 'value'); return v !== null ? v : N.text(this[H]).trim(); }
    return N.getAttr(this[H], 'value') || '';
  }
  set value(v) {
    const tag = this.localName;
    if (tag === 'input' || tag === 'textarea' || tag === 'select') N.control(this[H], 'value', String(v ?? ''));
    else N.setAttr(this[H], 'value', String(v));
  }
  get checked() { return N.control(this[H], 'checked'); }
  set checked(v) { N.control(this[H], 'checked', !!v); }
  get defaultChecked() { return this.hasAttribute('checked'); }
  get defaultValue() { return this.localName === 'textarea' ? N.text(this[H]) : N.getAttr(this[H], 'value') || ''; }
  get type() {
    const t = N.getAttr(this[H], 'type');
    const tag = this.localName;
    if (t !== null) return t.toLowerCase();
    return tag === 'input' ? 'text' : tag === 'button' ? 'submit' : tag === 'select' ? 'select-one' : tag === 'textarea' ? 'textarea' : '';
  }
  set type(v) { N.setAttr(this[H], 'type', String(v)); }
  get options() { return this.localName === 'select' ? this.querySelectorAll('option') : undefined; }
  get selectedIndex() {
    if (this.localName !== 'select') return undefined;
    const value = this.value;
    return [...this.querySelectorAll('option')].findIndex(o => o.value === value);
  }
  set selectedIndex(i) { const o = this.querySelectorAll('option')[i]; if (o) this.value = o.value; }
  get selectedOptions() { const i = this.selectedIndex; return i >= 0 ? [this.options[i]] : []; }
  get selected() {
    const select = this.closest('select');
    return select ? select.value === this.value : this.hasAttribute('selected');
  }
  set selected(v) { const select = this.closest('select'); if (select && v) select.value = this.value; }
  get form() { return this.closest('form'); }
  get elements() { return this.localName === 'form' ? this.querySelectorAll('input, select, textarea, button') : undefined; }
  get labels() { return this.id ? document.querySelectorAll('label[for="' + this.id + '"]') : []; }
  get files() { return this.type === 'file' ? [] : undefined; }
  get validity() { return { valid: true, valueMissing: false, typeMismatch: false, patternMismatch: false, tooLong: false, tooShort: false, customError: false }; }
  get validationMessage() { return ''; }
  get willValidate() { return true; }
  checkValidity() { return true; }
  reportValidity() { return true; }
  setCustomValidity() {}
  select() {} setSelectionRange() {}
  submit() { N.page('submit', this[H]); }
  requestSubmit() { if (dispatch(this, new SubmitEvent('submit', { bubbles: true, cancelable: true }))) this.submit(); }
  reset() {}
  // media
  play() { return Promise.resolve(); }
  pause() {}
  load() {}
  get paused() { return true; }
  canPlayType() { return ''; }
  // canvas
  getContext() { return null; }
  toDataURL() { return 'data:,'; }
  // img
  get complete() { return true; }
  get naturalWidth() { return this.offsetWidth; }
  get naturalHeight() { return this.offsetHeight; }
  decode() { return Promise.resolve(); }
  // dialog / details
  get open() { return this.hasAttribute('open'); }
  set open(v) { this.toggleAttribute('open', !!v); }
  show() { this.open = true; } showModal() { this.open = true; } close() { this.open = false; }
  // <template>: its contents as a fragment; <meta>: the content attribute.
  get content() {
    if (this.localName !== 'template') return N.getAttr(this[H], 'content') || '';
    return lazy(this, 'content', () => { const f = document.createDocumentFragment(); f.append(...this.childNodes); return f; });
  }
  set content(v) { N.setAttr(this[H], 'content', String(v)); }
}
defineHandlers(HTMLElement.prototype);
// Reflected attributes.
for (const [prop, attr] of [['title', 'title'], ['lang', 'lang'], ['dir', 'dir'], ['name', 'name'], ['rel', 'rel'], ['target', 'target'],
  ['alt', 'alt'], ['placeholder', 'placeholder'], ['htmlFor', 'for'], ['accessKey', 'accesskey'], ['autocomplete', 'autocomplete'],
  ['download', 'download'], ['media', 'media'], ['charset', 'charset'], ['crossOrigin', 'crossorigin'], ['integrity', 'integrity'],
  ['referrerPolicy', 'referrerpolicy'], ['srcset', 'srcset'], ['sizes', 'sizes'], ['loading', 'loading'], ['decoding', 'decoding'],
  ['enctype', 'enctype'], ['method', 'method'], ['httpEquiv', 'http-equiv'], ['role', 'role'], ['pattern', 'pattern'],
  ['min', 'min'], ['max', 'max'], ['step', 'step'], ['accept', 'accept'], ['wrap', 'wrap'], ['label', 'label'], ['width', 'width'], ['height', 'height'],
  ['colSpan', 'colspan'], ['rowSpan', 'rowspan'], ['inputMode', 'inputmode'], ['enterKeyHint', 'enterkeyhint'], ['nonce', 'nonce'], ['as', 'as']])
  Object.defineProperty(HTMLElement.prototype, prop, {
    get() { return N.getAttr(this[H], attr) || ''; },
    set(v) { N.setAttr(this[H], attr, String(v)); },
    configurable: true,
  });
for (const [prop, attr] of [['href', 'href'], ['src', 'src'], ['action', 'action'], ['formAction', 'formaction'], ['poster', 'poster'], ['cite', 'cite']])
  Object.defineProperty(HTMLElement.prototype, prop, {
    get() {
      const v = N.getAttr(this[H], attr);
      if (v === null) return prop === 'action' ? N.page('url') : '';
      return N.resolve(v) || v;
    },
    set(v) { N.setAttr(this[H], attr, String(v)); },
    configurable: true,
  });
for (const [prop, attr] of [['disabled', 'disabled'], ['required', 'required'], ['readOnly', 'readonly'], ['multiple', 'multiple'],
  ['autofocus', 'autofocus'], ['noValidate', 'novalidate'], ['defer', 'defer'], ['async', 'async'], ['noModule', 'nomodule'],
  ['controls', 'controls'], ['autoplay', 'autoplay'], ['loop', 'loop'], ['muted', 'muted'], ['playsInline', 'playsinline'],
  ['reversed', 'reversed'], ['isMap', 'ismap'], ['formNoValidate', 'formnovalidate'], ['draggable', 'draggable'], ['inert', 'inert']])
  Object.defineProperty(HTMLElement.prototype, prop, {
    get() { return N.getAttr(this[H], attr) !== null; },
    set(v) { this.toggleAttribute(attr, !!v); },
    configurable: true,
  });
// Anchors and areas: URL parts of href.
for (const part of ['protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin'])
  Object.defineProperty(HTMLElement.prototype, part, {
    get() { const href = this.href; if (!href) return ''; try { return new URL(href)[part]; } catch (e) { return ''; } },
    configurable: true,
  });

// --------------------------------------------------------------- document
class Document extends Node {
  get documentElement() { return this.children[0] || null; }
  get head() { return this.querySelector('head'); }
  get body() { return this.querySelector('body'); }
  get title() { const t = this.querySelector('title'); return t ? t.textContent.replace(/\s+/g, ' ').trim() : ''; }
  set title(v) {
    let t = this.querySelector('title');
    if (!t && this.head) { t = this.createElement('title'); this.head.appendChild(t); }
    if (t) t.textContent = String(v);
  }
  get URL() { return N.page('url'); }
  get documentURI() { return N.page('url'); }
  get location() { return g.location; }
  set location(v) { g.location.href = String(v); }
  get cookie() { return N.page('cookie'); }
  set cookie(v) { N.page('setCookie', String(v)); }
  get defaultView() { return g; }
  get readyState() { return readyState; }
  get activeElement() { return this.body; }
  get scrollingElement() { return this.documentElement; }
  get forms() { return this.querySelectorAll('form'); }
  get images() { return this.querySelectorAll('img'); }
  get links() { return this.querySelectorAll('a[href], area[href]'); }
  get scripts() { return this.querySelectorAll('script'); }
  get characterSet() { return 'UTF-8'; }
  get charset() { return 'UTF-8'; }
  get inputEncoding() { return 'UTF-8'; }
  get compatMode() { return 'CSS1Compat'; }
  get contentType() { return 'text/html'; }
  get visibilityState() { return 'visible'; }
  get hidden() { return false; }
  get referrer() { return ''; }
  get domain() { return location.hostname; }
  get currentScript() { return currentScript; }
  get implementation() {
    return { hasFeature: () => true, createHTMLDocument: title => createDetachedDocument(title),
      createDocument: () => createDetachedDocument(), createDocumentType: (name, publicId, systemId) => null };
  }
  get fonts() { return { ready: Promise.resolve(), load: () => Promise.resolve([]), check: () => true, addEventListener() {}, forEach() {} }; }
  getElementById(id) { return wrap(N.byId(this[H], String(id))); }
  getElementsByName(name) { return this.querySelectorAll('[name="' + String(name).replace(/"/g, '\\"') + '"]'); }
  createElement(tag) { return wrap(N.create('element', String(tag).toLowerCase())); }
  createElementNS(ns, tag) { return wrap(N.create('element', String(tag))); }
  createTextNode(text) { return wrap(N.create('text', String(text))); }
  createComment(text) { return wrap(N.create('comment', String(text))); }
  createDocumentFragment() { return wrap(N.create('fragment', '')); }
  createEvent(kind) { const e = new Event(''); e.initEvent = (type, bubbles, cancelable) => Object.assign(e, { type, bubbles: !!bubbles, cancelable: !!cancelable }); e.initCustomEvent = (type, b, c, detail) => Object.assign(e, { type, bubbles: !!b, cancelable: !!c, detail }); return e; }
  createRange() {
    return { setStart() {}, setEnd() {}, selectNode() {}, selectNodeContents() {}, collapse() {}, getBoundingClientRect: () => new DOMRect(),
      getClientRects: () => [], createContextualFragment: html => { const f = document.createDocumentFragment(); const d = document.createElement('div'); d.innerHTML = html; f.append(...d.childNodes); return f; } };
  }
  createTreeWalker(root, whatToShow = 0xFFFFFFFF, filter = null) { return new TreeWalker(root, whatToShow, filter); }
  createNodeIterator(root, whatToShow = 0xFFFFFFFF, filter = null) { return new NodeIterator(root, whatToShow, filter); }
  hasFocus() { return true; }
  getSelection() { return g.getSelection(); }
  elementFromPoint() { return null; }
  elementsFromPoint() { return []; }
  write(...html) { const body = this.body; if (body) body.insertAdjacentHTML('beforeend', html.join('')); }
  writeln(...html) { this.write(...html, '\n'); }
  open() { return this; }
  close() {}
  execCommand() { return false; }
  queryCommandSupported() { return false; }
}
defineHandlers(Document.prototype);
let readyState = 'loading';
let currentScript = null;

// HTML element type names: all elements share HTMLElement here.
for (const name of ['HTMLDivElement', 'HTMLSpanElement', 'HTMLAnchorElement', 'HTMLImageElement', 'HTMLInputElement', 'HTMLButtonElement',
  'HTMLFormElement', 'HTMLSelectElement', 'HTMLTextAreaElement', 'HTMLIFrameElement', 'HTMLScriptElement', 'HTMLLinkElement', 'HTMLStyleElement',
  'HTMLCanvasElement', 'HTMLVideoElement', 'HTMLAudioElement', 'HTMLMediaElement', 'HTMLTemplateElement', 'HTMLBodyElement', 'HTMLHeadElement',
  'HTMLHtmlElement', 'HTMLParagraphElement', 'HTMLLIElement', 'HTMLUListElement', 'HTMLOListElement', 'HTMLTableElement', 'HTMLTableRowElement',
  'HTMLTableCellElement', 'HTMLOptionElement', 'HTMLLabelElement', 'HTMLHeadingElement', 'HTMLMetaElement', 'HTMLDetailsElement',
  'HTMLDialogElement', 'HTMLUnknownElement', 'HTMLPreElement', 'HTMLHRElement', 'HTMLBRElement', 'HTMLPictureElement', 'HTMLSourceElement',
  'HTMLFieldSetElement', 'HTMLLegendElement', 'HTMLProgressElement', 'HTMLSlotElement', 'SVGElement', 'SVGSVGElement', 'SVGGraphicsElement'])
  g[name] = HTMLElement;
Object.assign(g, { Node, Element, HTMLElement, CharacterData, Text, Comment, Document, HTMLDocument: Document, DocumentFragment, ShadowRoot: DocumentFragment });

const document = wrap(N.page('document'));
g.document = document;

// ------------------------------------------------------------------ window
Object.setPrototypeOf(g, EventTarget.prototype);
// Bare addEventListener(...) calls have no `this`: bind them to window.
for (const name of ['addEventListener', 'removeEventListener', 'dispatchEvent'])
  g[name] = EventTarget.prototype[name].bind(g);
defineHandlers(g);
for (const name of ['window', 'self', 'top', 'parent', 'frames', 'globalThis']) g[name] = g;
Object.assign(g, { name: '', closed: false, opener: null, frameElement: null, length: 0, isSecureContext: N.page('url').startsWith('https:'),
  origin: '', devicePixelRatio: 1 });

class DOMRect {
  constructor(x = 0, y = 0, width = 0, height = 0) { Object.assign(this, { x, y, width, height }); }
  get top() { return Math.min(this.y, this.y + this.height); }
  get left() { return Math.min(this.x, this.x + this.width); }
  get right() { return Math.max(this.x, this.x + this.width); }
  get bottom() { return Math.max(this.y, this.y + this.height); }
  toJSON() { const { x, y, width, height, top, left, right, bottom } = this; return { x, y, width, height, top, left, right, bottom }; }
}
g.DOMRect = DOMRect;
g.DOMRectReadOnly = DOMRect;

// --- URL ---
const encodeForm = s => encodeURIComponent(s).replace(/%20/g, '+').replace(/[!'()~]/g, c => '%' + c.charCodeAt(0).toString(16).toUpperCase());
const decodeForm = s => { try { return decodeURIComponent(s.replace(/\+/g, ' ')); } catch (e) { return s; } };
class URLSearchParams {
  constructor(init = '') {
    hidden(this, '_list', []);
    hidden(this, '_url', null);
    if (init instanceof URLSearchParams) this._list.push(...init._list.map(p => [...p]));
    else if (typeof init === 'object' && init !== null) {
      if (typeof init[Symbol.iterator] === 'function') for (const [k, v] of init) this._list.push([String(k), String(v)]);
      else for (const k of Object.keys(init)) this._list.push([k, String(init[k])]);
    } else {
      String(init).replace(/^\?/, '').split('&').filter(Boolean).forEach(pair => {
        const i = pair.indexOf('=');
        this._list.push(i < 0 ? [decodeForm(pair), ''] : [decodeForm(pair.slice(0, i)), decodeForm(pair.slice(i + 1))]);
      });
    }
  }
  _update() { if (this._url) this._url._setSearch(this.toString()); }
  get size() { return this._list.length; }
  append(k, v) { this._list.push([String(k), String(v)]); this._update(); }
  delete(k) { this._list = this._list.filter(p => p[0] !== String(k)); this._update(); }
  get(k) { const p = this._list.find(p => p[0] === String(k)); return p ? p[1] : null; }
  getAll(k) { return this._list.filter(p => p[0] === String(k)).map(p => p[1]); }
  has(k) { return this._list.some(p => p[0] === String(k)); }
  set(k, v) {
    k = String(k);
    const i = this._list.findIndex(p => p[0] === k);
    if (i < 0) this._list.push([k, String(v)]);
    else { this._list[i][1] = String(v); this._list = this._list.filter((p, j) => j <= i || p[0] !== k); }
    this._update();
  }
  sort() { this._list.sort((a, b) => a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0); this._update(); }
  forEach(fn, self) { for (const [k, v] of this._list) fn.call(self, v, k, this); }
  keys() { return this._list.map(p => p[0])[Symbol.iterator](); }
  values() { return this._list.map(p => p[1])[Symbol.iterator](); }
  entries() { return this._list.map(p => [...p])[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
  toString() { return this._list.map(([k, v]) => encodeForm(k) + '=' + encodeForm(v)).join('&'); }
}
g.URLSearchParams = URLSearchParams;
class URL {
  constructor(url, base) {
    url = String(url);
    let absolute;
    if (base === undefined) {
      if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(url)) throw new TypeError("Failed to construct 'URL': Invalid URL");
      absolute = N.resolve(url);
    } else {
      absolute = N.resolve(url, String(base instanceof URL ? base.href : base));
    }
    if (!absolute) throw new TypeError("Failed to construct 'URL': Invalid URL");
    hidden(this, '_href', absolute);
    hidden(this, '_params', null);
  }
  static canParse(url, base) { try { new URL(url, base); return true; } catch (e) { return false; } }
  _parts() { return N.urlParts(this._href) || ['', '', '', '', '', '', '']; }
  _setSearch(s) { this.search = s; }
  get href() { return this._href; }
  set href(v) { this._href = new URL(v)._href; }
  get protocol() { return this._parts()[0]; }
  get host() { return this._parts()[1]; }
  get hostname() { return this._parts()[2]; }
  get port() { return this._parts()[3]; }
  get pathname() { return this._parts()[4]; }
  get search() { return this._parts()[5]; }
  get hash() { return this._parts()[6]; }
  get origin() { const p = this._parts(); return p[0] === 'http:' || p[0] === 'https:' ? p[0] + '//' + p[1] : 'null'; }
  get username() { return ''; }
  get password() { return ''; }
  _rebuild(parts) {
    const [protocol, host, , , pathname, search, hash] = parts;
    this._href = N.resolve(protocol + '//' + host + pathname + search + hash) || this._href;
  }
  set search(v) { const p = this._parts(); v = String(v); p[5] = v && !v.startsWith('?') ? '?' + v : v === '?' ? '' : v; this._rebuild(p); }
  set hash(v) { const p = this._parts(); v = String(v); p[6] = v && !v.startsWith('#') ? '#' + v : v === '#' ? '' : v; this._rebuild(p); }
  set pathname(v) { const p = this._parts(); v = String(v); p[4] = v.startsWith('/') ? v : '/' + v; this._rebuild(p); }
  set host(v) { const p = this._parts(); p[1] = String(v); this._rebuild(p); }
  set hostname(v) { const p = this._parts(); p[1] = String(v) + (p[3] ? ':' + p[3] : ''); this._rebuild(p); }
  set port(v) { const p = this._parts(); p[1] = p[2] + (String(v) ? ':' + v : ''); this._rebuild(p); }
  set protocol(v) { const p = this._parts(); p[0] = String(v).replace(/:?$/, ':'); this._rebuild(p); }
  get searchParams() {
    if (!this._params) { this._params = new URLSearchParams(this.search); this._params._url = this; }
    return this._params;
  }
  toString() { return this._href; }
  toJSON() { return this._href; }
  static createObjectURL() { return 'blob:' + N.page('url'); }
  static revokeObjectURL() {}
}
g.URL = URL;
g.webkitURL = URL;

// --- location, history ---
const location = Object.create(null);
for (const part of ['href', 'protocol', 'host', 'hostname', 'port', 'pathname', 'search', 'hash', 'origin'])
  Object.defineProperty(location, part, {
    get() { return new URL(N.page('url'))[part]; },
    set(v) {
      if (part === 'href') { N.page('navigate', String(v)); return; }
      const u = new URL(N.page('url'));
      u[part] = v;
      N.page('navigate', u.href);
    },
    enumerable: true,
  });
location.assign = url => N.page('navigate', String(url));
location.replace = url => N.page('replace', String(url));
location.reload = () => N.page('replace', N.page('url'));
location.toString = () => N.page('url');
location.ancestorOrigins = [];
Object.defineProperty(g, 'location', { get: () => location, set: v => N.page('navigate', String(v)), configurable: true });
const history = { length: 1, state: null, scrollRestoration: 'auto',
  pushState(state) { this.state = state; }, replaceState(state) { this.state = state; },
  back() {}, forward() {}, go() {} };
g.history = history;

// --- navigator, screen, viewport ---
g.navigator = {
  userAgent: 'Mozilla/5.0 (X11; Linux x86_64) Vireo/0.1 Talon/0.1', appName: 'Netscape', appVersion: '5.0 (X11)', appCodeName: 'Mozilla',
  product: 'Gecko', productSub: '20030107', vendor: '', vendorSub: '', platform: 'Linux x86_64', language: 'en-US', languages: ['en-US', 'en'],
  onLine: true, cookieEnabled: true, webdriver: false, hardwareConcurrency: 4, maxTouchPoints: 0, doNotTrack: '1', pdfViewerEnabled: false,
  plugins: [], mimeTypes: [], javaEnabled: () => false, sendBeacon: () => true, vibrate: () => false,
  clipboard: { writeText: () => Promise.resolve(), readText: () => Promise.resolve('') },
  permissions: { query: () => Promise.resolve({ state: 'denied', addEventListener() {} }) },
  mediaDevices: { enumerateDevices: () => Promise.resolve([]), getUserMedia: () => Promise.reject(new DOMException('Not allowed', 'NotAllowedError')) },
  serviceWorker: undefined, geolocation: undefined,
  userAgentData: { brands: [{ brand: 'Vireo', version: '0' }], mobile: false, platform: 'Linux', getHighEntropyValues: () => Promise.resolve({}) },
};
g.screen = { get width() { return N.page('width'); }, get height() { return N.page('height'); }, get availWidth() { return N.page('width'); },
  get availHeight() { return N.page('height'); }, colorDepth: 24, pixelDepth: 24, orientation: { type: 'landscape-primary', angle: 0, addEventListener() {} } };
for (const name of ['innerWidth', 'outerWidth']) Object.defineProperty(g, name, { get: () => N.page('width'), configurable: true });
for (const name of ['innerHeight', 'outerHeight']) Object.defineProperty(g, name, { get: () => N.page('height'), configurable: true });
for (const name of ['scrollY', 'pageYOffset']) Object.defineProperty(g, name, { get: () => N.page('scrollY'), configurable: true });
for (const name of ['scrollX', 'pageXOffset', 'screenX', 'screenY', 'screenLeft', 'screenTop']) Object.defineProperty(g, name, { get: () => 0, configurable: true });
const scrollTo = relative => (a, b) => {
  const y = typeof a === 'object' && a !== null ? +a.top : +b;
  if (!isNaN(y)) N.page('scrollTo', relative ? N.page('scrollY') + y : y);
};
g.scrollTo = scrollTo(false);
g.scroll = scrollTo(false);
g.scrollBy = scrollTo(true);
g.getComputedStyle = el => {
  if (!(el instanceof Element)) throw new TypeError("getComputedStyle: parameter 1 is not of type 'Element'");
  const initial = { display: 'inline', position: 'static', visibility: 'visible', opacity: '1', float: 'none', overflow: 'visible', transform: 'none',
    'box-sizing': 'content-box', 'z-index': 'auto' };
  const value = p => { const v = N.computed(el[H], p); return v !== null ? v : initial[p] || ''; };
  return new Proxy({ getPropertyValue: value }, {
    get(t, k) { return typeof k === 'symbol' || k in t ? t[k] : value(kebab(k)); },
  });
};
g.matchMedia = query => {
  query = String(query);
  return { media: query, matches: N.page('media', query), onchange: null,
    addListener() {}, removeListener() {}, addEventListener() {}, removeEventListener() {}, dispatchEvent() { return true; } };
};
g.getSelection = () => ({ toString: () => '', rangeCount: 0, isCollapsed: true, removeAllRanges() {}, addRange() {}, getRangeAt() { return document.createRange(); },
  collapse() {}, selectAllChildren() {} });
g.alert = msg => console.info('alert: ' + msg);
g.confirm = () => false;
g.prompt = () => null;
g.print = () => {};
g.open = () => null;
g.close = () => {};
g.focus = () => {};
g.blur = () => {};
// MessageChannel: two ports; a message arrives as a task (React's
// scheduler queues its work this way).
g.MessagePort = class MessagePort extends EventTarget {
  constructor() { super(); this.onmessage = null; this.onmessageerror = null; hidden(this, '_other', null); hidden(this, '_closed', false); }
  postMessage(data) {
    const target = this._other;
    if (!target || this._closed) return;
    data = structuredClone(data);
    setTimeout(() => {
      if (target._closed) return;
      const e = new MessageEvent('message', { data });
      if (typeof target.onmessage === 'function') { try { target.onmessage.call(target, e); } catch (err) { report(err); } }
      target.dispatchEvent(e);
    }, 0);
  }
  start() {}
  close() { this._closed = true; }
};
g.MessageChannel = class MessageChannel {
  constructor() {
    this.port1 = new MessagePort();
    this.port2 = new MessagePort();
    this.port1._other = this.port2;
    this.port2._other = this.port1;
  }
};
g.BroadcastChannel = class BroadcastChannel extends EventTarget {
  constructor(name) { super(); this.name = String(name); this.onmessage = null; }
  postMessage() {}
  close() {}
};
g.postMessage = (data, origin) => setTimeout(() => dispatch(g, new MessageEvent('message', { data, origin: location.origin, source: g })), 0);
g.reportError = report;

// --- storage ---
class Storage {
  constructor(persistent) {
    hidden(this, '_items', new Map());
    hidden(this, '_persistent', !!persistent);
    hidden(this, '_saving', false);
    if (persistent) {
      // Saved by an earlier visit to this site.
      try {
        const saved = N.page('storage');
        if (saved) for (const [k, v] of Object.entries(JSON.parse(saved))) this._items.set(k, String(v));
      } catch (e) {}
    }
  }
  _changed() {
    if (!this._persistent || this._saving) return;
    this._saving = true;
    // One write for a burst of changes.
    queueMicrotask(() => {
      this._saving = false;
      N.page('saveStorage', JSON.stringify(Object.fromEntries(this._items)));
    });
  }
  get length() { return this._items.size; }
  key(i) { return [...this._items.keys()][i] ?? null; }
  getItem(k) { k = String(k); return this._items.has(k) ? this._items.get(k) : null; }
  setItem(k, v) {
    k = String(k);
    v = String(v);
    let size = k.length + v.length;
    for (const [key, value] of this._items) if (key !== k) size += key.length + value.length;
    if (size > 5 * 1024 * 1024) throw new DOMException("Setting the value of '" + k + "' exceeded the quota.", 'QuotaExceededError');
    this._items.set(k, v);
    this._changed();
  }
  removeItem(k) { if (this._items.delete(String(k))) this._changed(); }
  clear() { if (this._items.size) { this._items.clear(); this._changed(); } }
}
const storage = persistent => new Proxy(new Storage(persistent), {
  get(t, k) { if (typeof k === 'symbol' || k in t) { const v = t[k]; return typeof v === 'function' ? v.bind(t) : v; } return t.getItem(k) ?? undefined; },
  set(t, k, v) { t.setItem(k, v); return true; },
  deleteProperty(t, k) { t.removeItem(k); return true; },
  ownKeys(t) { return [...t._items.keys()]; },
  getOwnPropertyDescriptor(t, k) { return t._items.has(k) ? { value: t._items.get(k), enumerable: true, configurable: true, writable: true } : undefined; },
});
g.Storage = Storage;
g.localStorage = storage(true);   // kept between runs (per site)
g.sessionStorage = storage(false); // only while the page is open

// --- performance, crypto ---
const start = N.page('now');
g.performance = {
  now: () => N.page('now') - start, timeOrigin: Date.now(), timing: { navigationStart: Date.now() }, navigation: { type: 0 },
  mark() {}, measure() {}, clearMarks() {}, clearMeasures() {}, getEntries: () => [], getEntriesByType: () => [], getEntriesByName: () => [],
};
g.crypto = {
  getRandomValues(a) { for (let i = 0; i < a.length; ++i) a[i] = Math.floor(Math.random() * 256); return a; },
  randomUUID() { return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, c => { const r = Math.random() * 16 | 0; return (c === 'x' ? r : (r & 3) | 8).toString(16); }); },
  subtle: {},
};

// --- timers ---
// The page runs due timers from its event loop (see __vireo.runTimers).
let timerId = 0;
const timers = new Map();
const addTimer = (fn, delay, args, repeat) => {
  if (typeof fn !== 'function') { const code = String(fn); fn = () => (0, eval)(code); }
  delay = Math.max(0, Number(delay) || 0);
  const id = ++timerId;
  timers.set(id, { fn, args, due: performance.now() + delay, interval: repeat ? Math.max(4, delay) : null });
  return id;
};
g.setTimeout = (fn, delay, ...args) => addTimer(fn, delay, args, false);
g.setInterval = (fn, delay, ...args) => addTimer(fn, delay, args, true);
g.clearTimeout = id => { timers.delete(id); };
g.clearInterval = id => { timers.delete(id); };
// Animation frames come at 30 per second at most (Vireo has no animations to keep smooth).
g.requestAnimationFrame = fn => addTimer(() => fn(performance.now()), 33, [], false);
g.cancelAnimationFrame = id => { timers.delete(id); };
g.requestIdleCallback = fn => addTimer(() => fn({ didTimeout: false, timeRemaining: () => 10 }), 1, [], false);
g.cancelIdleCallback = id => { timers.delete(id); };

// --- Documents apart from the page (createHTMLDocument, DOMParser) ---
// A separate tree: nothing in it is shown, loaded or run.
function createDetachedDocument(title) {
  const root = N.create('fragment');
  const doc = Object.create(Document.prototype);
  hidden(doc, H, root);
  for (const [k, v] of [['nodeType', 9], ['nodeName', '#document'], ['defaultView', null], ['readyState', 'complete'], ['currentScript', null], ['activeElement', null]])
    Object.defineProperty(doc, k, { value: v });
  cache.set(root, doc);
  const html = document.createElement('html');
  html.append(document.createElement('head'), document.createElement('body'));
  doc.appendChild(html);
  if (title !== undefined) doc.title = title;
  return doc;
}
g.DOMParser = class DOMParser {
  parseFromString(text, type = 'text/html') {
    const doc = createDetachedDocument();
    text = String(text);
    const head = /<head[^>]*>([\s\S]*?)<\/head>/i.exec(text);
    if (head) { doc.head.innerHTML = head[1]; text = text.replace(head[0], ''); }
    const body = /<body[^>]*>([\s\S]*)<\/body>/i.exec(text);
    doc.body.innerHTML = body ? body[1] : text.replace(/<!doctype[^>]*>|<\/?html[^>]*>/gi, '');
    return doc;
  }
};
g.XMLSerializer = class XMLSerializer { serializeToString(node) { return node.nodeType === 9 ? node.documentElement.outerHTML : node.outerHTML ?? node.textContent; } };

// --- TreeWalker, NodeIterator ---
g.NodeFilter = { FILTER_ACCEPT: 1, FILTER_REJECT: 2, FILTER_SKIP: 3, SHOW_ALL: 0xFFFFFFFF, SHOW_ELEMENT: 0x1,
  SHOW_ATTRIBUTE: 0x2, SHOW_TEXT: 0x4, SHOW_CDATA_SECTION: 0x8, SHOW_PROCESSING_INSTRUCTION: 0x40, SHOW_COMMENT: 0x80,
  SHOW_DOCUMENT: 0x100, SHOW_DOCUMENT_TYPE: 0x200, SHOW_DOCUMENT_FRAGMENT: 0x400 };
// 1 accept, 2 reject (skip the subtree too), 3 skip (just this node)
function acceptNode(walker, node) {
  if (!(walker.whatToShow & (1 << (node.nodeType - 1)))) return 3;
  const f = walker.filter;
  if (!f) return 1;
  return Number(typeof f === 'function' ? f(node) : f.acceptNode(node)) || 1;
}
class TreeWalker {
  constructor(root, whatToShow, filter) { this.root = root; this.whatToShow = whatToShow >>> 0; this.filter = filter; this.currentNode = root; }
  parentNode() {
    for (let n = this.currentNode; n && n !== this.root;) {
      n = n.parentNode;
      if (n && acceptNode(this, n) === 1) return this.currentNode = n;
    }
    return null;
  }
  _child(first) {
    let n = first ? this.currentNode.firstChild : this.currentNode.lastChild;
    while (n) {
      const r = acceptNode(this, n);
      if (r === 1) return this.currentNode = n;
      if (r === 3) { const c = first ? n.firstChild : n.lastChild; if (c) { n = c; continue; } }
      while (n) {
        const sib = first ? n.nextSibling : n.previousSibling;
        if (sib) { n = sib; break; }
        const p = n.parentNode;
        if (!p || p === this.root || p === this.currentNode) return null;
        n = p;
      }
    }
    return null;
  }
  firstChild() { return this._child(true); }
  lastChild() { return this._child(false); }
  _sibling(next) {
    let n = this.currentNode;
    if (n === this.root) return null;
    while (true) {
      let sib = next ? n.nextSibling : n.previousSibling;
      while (sib) {
        n = sib;
        const r = acceptNode(this, n);
        if (r === 1) return this.currentNode = n;
        sib = next ? n.firstChild : n.lastChild;
        if (r === 2 || !sib) sib = next ? n.nextSibling : n.previousSibling;
      }
      n = n.parentNode;
      if (!n || n === this.root || acceptNode(this, n) === 1) return null;
    }
  }
  nextSibling() { return this._sibling(true); }
  previousSibling() { return this._sibling(false); }
  previousNode() {
    let n = this.currentNode;
    while (n !== this.root) {
      let sib = n.previousSibling;
      while (sib) {
        n = sib;
        let r = acceptNode(this, n);
        while (r !== 2 && n.lastChild) { n = n.lastChild; r = acceptNode(this, n); }
        if (r === 1) return this.currentNode = n;
        sib = n.previousSibling;
      }
      if (n === this.root || !n.parentNode) return null;
      n = n.parentNode;
      if (acceptNode(this, n) === 1) return this.currentNode = n;
    }
    return null;
  }
  nextNode() {
    let n = this.currentNode, r = 1;
    while (true) {
      while (r !== 2 && n.firstChild) {
        n = n.firstChild;
        r = acceptNode(this, n);
        if (r === 1) return this.currentNode = n;
      }
      let next = null;
      for (let t = n; t && t !== this.root; t = t.parentNode) {
        if (t.nextSibling) { next = t.nextSibling; break; }
      }
      if (!next) return null;
      n = next;
      r = acceptNode(this, n);
      if (r === 1) return this.currentNode = n;
    }
  }
}
g.TreeWalker = TreeWalker;
class NodeIterator {
  constructor(root, whatToShow, filter) {
    this.root = root; this.whatToShow = whatToShow >>> 0; this.filter = filter;
    this.referenceNode = root; this.pointerBeforeReferenceNode = true;
  }
  _following(n) {
    if (n.firstChild) return n.firstChild;
    for (let t = n; t && t !== this.root; t = t.parentNode) if (t.nextSibling) return t.nextSibling;
    return null;
  }
  _preceding(n) {
    if (n === this.root) return null;
    let p = n.previousSibling;
    if (!p) return n.parentNode;
    while (p.lastChild) p = p.lastChild;
    return p;
  }
  nextNode() {
    let n = this.referenceNode, before = this.pointerBeforeReferenceNode;
    while (true) {
      if (!before) { n = this._following(n); if (!n) return null; } else before = false;
      if (acceptNode(this, n) === 1) { this.referenceNode = n; this.pointerBeforeReferenceNode = false; return n; }
    }
  }
  previousNode() {
    let n = this.referenceNode, before = this.pointerBeforeReferenceNode;
    while (true) {
      if (before) { n = this._preceding(n); if (!n) return null; } else before = true;
      if (acceptNode(this, n) === 1) { this.referenceNode = n; this.pointerBeforeReferenceNode = true; return n; }
    }
  }
  detach() {}
}
g.NodeIterator = NodeIterator;

// --- observers and other constructors ---
// IntersectionObserver reports everything as visible right away, so
// lazy-loading code loads its images.
g.IntersectionObserver = class IntersectionObserver {
  constructor(callback, options = {}) { this._callback = callback; this.root = options.root || null; this.rootMargin = options.rootMargin || '0px'; this.thresholds = [0]; }
  observe(target) {
    queueMicrotask(() => {
      const rect = target.getBoundingClientRect();
      try {
        this._callback([{ target, isIntersecting: true, intersectionRatio: 1, boundingClientRect: rect, intersectionRect: rect, rootBounds: null, time: performance.now() }], this);
      } catch (e) { report(e); }
    });
  }
  unobserve() {} disconnect() {} takeRecords() { return []; }
};
// ResizeObserver: reports a target's size when observed, then whenever a
// layout changes it (the page calls __vireo.layoutChanged after layout).
const resizeObservers = new Set();
let resizeCheckQueued = false;
function checkResizes() {
  resizeCheckQueued = false;
  for (const observer of [...resizeObservers]) {
    const entries = [];
    for (const [target, last] of observer._targets) {
      if (!target.isConnected) continue;
      const r = target.getBoundingClientRect();
      const cs = getComputedStyle(target);
      const px = v => parseFloat(v) || 0;
      const width = Math.max(0, r.width - px(cs.paddingLeft) - px(cs.paddingRight) - px(cs.borderLeftWidth) - px(cs.borderRightWidth));
      const height = Math.max(0, r.height - px(cs.paddingTop) - px(cs.paddingBottom) - px(cs.borderTopWidth) - px(cs.borderBottomWidth));
      if (last && last.width === width && last.height === height) continue;
      observer._targets.set(target, { width, height });
      const contentRect = { x: px(cs.paddingLeft), y: px(cs.paddingTop), width, height, top: px(cs.paddingTop), left: px(cs.paddingLeft),
        right: px(cs.paddingLeft) + width, bottom: px(cs.paddingTop) + height, toJSON() { return this; } };
      entries.push({ target, contentRect, contentBoxSize: [{ inlineSize: width, blockSize: height }],
        borderBoxSize: [{ inlineSize: r.width, blockSize: r.height }], devicePixelContentBoxSize: [{ inlineSize: width, blockSize: height }] });
    }
    if (entries.length) { try { observer._callback(entries, observer); } catch (e) { report(e); } }
  }
}
function queueResizeCheck() {
  if (resizeCheckQueued) return;
  resizeCheckQueued = true;
  setTimeout(checkResizes, 0);
}
g.ResizeObserver = class ResizeObserver {
  constructor(callback) {
    if (typeof callback !== 'function') throw new TypeError("Failed to construct 'ResizeObserver': parameter 1 is not of type 'Function'.");
    hidden(this, '_callback', callback);
    hidden(this, '_targets', new Map());
  }
  observe(target) {
    if (!this._targets.has(target)) this._targets.set(target, null);
    resizeObservers.add(this);
    queueResizeCheck();
  }
  unobserve(target) { this._targets.delete(target); if (!this._targets.size) resizeObservers.delete(this); }
  disconnect() { this._targets.clear(); resizeObservers.delete(this); }
};
for (const name of ['MutationObserver', 'PerformanceObserver', 'ReportingObserver'])
  g[name] = class { constructor(callback) { this._callback = callback; } observe() {} unobserve() {} disconnect() {} takeRecords() { return []; } };
g.PerformanceObserver.supportedEntryTypes = [];
g.Image = class Image { constructor(width, height) {
  const img = document.createElement('img');
  if (width !== undefined) img.width = width;
  if (height !== undefined) img.height = height;
  return img;
} };
g.Option = class Option { constructor(text, value, defaultSelected, selected) {
  const o = document.createElement('option');
  if (text !== undefined) o.textContent = text;
  if (value !== undefined) o.setAttribute('value', value);
  if (defaultSelected) o.setAttribute('selected', '');
  return o;
} };
g.CSS = {
  supports: () => false,
  escape: s => String(s).replace(/[^a-zA-Z0-9_ -￿-]/g, c => '\\' + c).replace(/^(\d)/, '\\3$1 '),
};
g.AbortController = class AbortController {
  constructor() { this.signal = new AbortSignal(); }
  abort(reason) { this.signal._abort(reason); }
};
g.AbortSignal = class AbortSignal extends EventTarget {
  constructor() { super(); this.aborted = false; this.reason = undefined; this.onabort = null; }
  _abort(reason) {
    if (this.aborted) return;
    this.aborted = true;
    this.reason = reason ?? new DOMException('signal is aborted without reason', 'AbortError');
    const e = new Event('abort');
    if (typeof this.onabort === 'function') this.onabort(e);
    this.dispatchEvent(e);
  }
  throwIfAborted() { if (this.aborted) throw this.reason; }
  static abort(reason) { const s = new AbortSignal(); s._abort(reason); return s; }
  static timeout(ms) { const s = new AbortSignal(); setTimeout(() => s._abort(new DOMException('signal timed out', 'TimeoutError')), ms); return s; }
};
g.TextEncoder = class TextEncoder {
  get encoding() { return 'utf-8'; }
  encode(s = '') { const bytes = unescape(encodeURIComponent(String(s))); const out = new Uint8Array(bytes.length); for (let i = 0; i < bytes.length; ++i) out[i] = bytes.charCodeAt(i); return out; }
};
g.TextDecoder = class TextDecoder {
  constructor(encoding = 'utf-8') { this.encoding = encoding; }
  decode(buffer) {
    if (!buffer) return '';
    const bytes = buffer instanceof ArrayBuffer ? new Uint8Array(buffer) : new Uint8Array(buffer.buffer || buffer, buffer.byteOffset || 0, buffer.byteLength);
    let s = '';
    for (const b of bytes) s += String.fromCharCode(b);
    try { return decodeURIComponent(escape(s)); } catch (e) { return s; }
  }
};
// Custom elements are registered (so code waiting on whenDefined() waits
// for real) but not upgraded: pages show their server-rendered markup.
g.CustomElementRegistry = class CustomElementRegistry {
  constructor() { hidden(this, '_defined', new Map()); hidden(this, '_waiting', new Map()); }
  define(name, constructor) {
    name = String(name);
    if (!/^[a-z][a-z0-9._\u00b7-]*-[a-z0-9._\u00b7-]*$/.test(name)) throw new DOMException("'" + name + "' is not a valid custom element name", 'SyntaxError');
    if (this._defined.has(name)) throw new DOMException("'" + name + "' has already been defined", 'NotSupportedError');
    if (typeof constructor !== 'function') throw new TypeError('The constructor must be a function');
    this._defined.set(name, constructor);
    const waiting = this._waiting.get(name);
    if (waiting) { this._waiting.delete(name); waiting.resolve(constructor); }
  }
  get(name) { return this._defined.get(String(name)); }
  getName(constructor) { for (const [n, c] of this._defined) if (c === constructor) return n; return null; }
  whenDefined(name) {
    name = String(name);
    if (this._defined.has(name)) return Promise.resolve(this._defined.get(name));
    let waiting = this._waiting.get(name);
    if (!waiting) {
      let resolve;
      const promise = new Promise(r => resolve = r);
      this._waiting.set(name, waiting = { promise, resolve });
    }
    return waiting.promise;
  }
  upgrade() {}
};
g.customElements = new g.CustomElementRegistry();
// --- fetch, XMLHttpRequest ---
class Headers {
  constructor(init) {
    hidden(this, '_list', []);
    if (init instanceof Headers) init.forEach((v, k) => this.append(k, v));
    else if (Array.isArray(init)) for (const [k, v] of init) this.append(k, v);
    else if (init && typeof init === 'object') for (const k of Object.keys(init)) this.append(k, init[k]);
  }
  append(k, v) { this._list.push([String(k).toLowerCase(), String(v)]); }
  set(k, v) { this.delete(k); this.append(k, v); }
  get(k) { const v = this._list.filter(p => p[0] === String(k).toLowerCase()).map(p => p[1]); return v.length ? v.join(', ') : null; }
  has(k) { return this._list.some(p => p[0] === String(k).toLowerCase()); }
  delete(k) { this._list = this._list.filter(p => p[0] !== String(k).toLowerCase()); }
  forEach(fn, self) { for (const [k, v] of this.entries()) fn.call(self, v, k, this); }
  entries() {
    const names = [...new Set(this._list.map(p => p[0]))].sort();
    return names.map(n => [n, this.get(n)])[Symbol.iterator]();
  }
  keys() { return [...this.entries()].map(e => e[0])[Symbol.iterator](); }
  values() { return [...this.entries()].map(e => e[1])[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
  getSetCookie() { return []; }
}
g.Headers = Headers;

class FormData {
  constructor(form) {
    hidden(this, '_list', []);
    if (form instanceof Element) {
      for (const el of form.querySelectorAll('input, select, textarea')) {
        const name = el.getAttribute('name');
        if (!name || el.disabled) continue;
        const type = el.type;
        if (type === 'submit' || type === 'button' || type === 'reset' || type === 'file' || type === 'image') continue;
        if ((type === 'checkbox' || type === 'radio') && !el.checked) continue;
        this._list.push([name, el.value]);
      }
    }
  }
  append(k, v) { this._list.push([String(k), v instanceof Blob ? v : String(v)]); }
  set(k, v) { this.delete(k); this.append(k, v); }
  get(k) { const p = this._list.find(p => p[0] === String(k)); return p ? p[1] : null; }
  getAll(k) { return this._list.filter(p => p[0] === String(k)).map(p => p[1]); }
  has(k) { return this._list.some(p => p[0] === String(k)); }
  delete(k) { this._list = this._list.filter(p => p[0] !== String(k)); }
  forEach(fn, self) { for (const [k, v] of this._list) fn.call(self, v, k, this); }
  entries() { return this._list.map(p => [...p])[Symbol.iterator](); }
  keys() { return this._list.map(p => p[0])[Symbol.iterator](); }
  values() { return this._list.map(p => p[1])[Symbol.iterator](); }
  [Symbol.iterator]() { return this.entries(); }
}
g.FormData = FormData;

class Blob {
  constructor(parts = [], options = {}) {
    hidden(this, '_text', parts.map(p => p instanceof Blob ? p._text : String(p)).join(''));
    this.type = String(options.type || '');
  }
  get size() { return unescape(encodeURIComponent(this._text)).length; }
  text() { return Promise.resolve(this._text); }
  arrayBuffer() { return Promise.resolve(new TextEncoder().encode(this._text).buffer); }
  slice(start, end, type) { return new Blob([this._text.slice(start, end)], { type }); }
}
g.Blob = Blob;
g.File = class File extends Blob { constructor(parts, name, options) { super(parts, options); this.name = String(name); this.lastModified = Date.now(); } };

// A body for the network: [text, content type or null].
function encodeBody(body) {
  if (body === undefined || body === null) return [null, null];
  if (body instanceof URLSearchParams) return [body.toString(), 'application/x-www-form-urlencoded;charset=UTF-8'];
  if (body instanceof FormData) {
    const boundary = '----VireoFormBoundary' + Math.random().toString(36).slice(2);
    let out = '';
    for (const [k, v] of body) {
      out += '--' + boundary + '\r\nContent-Disposition: form-data; name="' + k.replace(/"/g, '%22') + '"';
      if (v instanceof Blob) out += '; filename="' + (v.name || 'blob') + '"\r\nContent-Type: ' + (v.type || 'application/octet-stream');
      out += '\r\n\r\n' + (v instanceof Blob ? v._text : v) + '\r\n';
    }
    return [out + '--' + boundary + '--\r\n', 'multipart/form-data; boundary=' + boundary];
  }
  if (body instanceof Blob) return [body._text, body.type || null];
  if (body instanceof ArrayBuffer || ArrayBuffer.isView(body)) return [new TextDecoder().decode(body), null];
  return [String(body), 'text/plain;charset=UTF-8'];
}

class Response {
  constructor(body = null, init = {}) {
    hidden(this, '_body', body === null || body === undefined ? '' : encodeBody(body)[0]);
    this.status = init.status ?? 200;
    this.statusText = init.statusText ?? '';
    this.headers = init.headers instanceof Headers ? init.headers : new Headers(init.headers);
    this.url = init.url ?? '';
    this.type = 'basic';
    this.redirected = !!init.redirected;
    hidden(this, '_used', false);
  }
  get ok() { return this.status >= 200 && this.status < 300; }
  get bodyUsed() { return this._used; }
  get body() { return null; }
  _consume() {
    if (this._used) return Promise.reject(new TypeError('Body has already been consumed.'));
    this._used = true;
    return Promise.resolve(this._body);
  }
  text() { return this._consume(); }
  json() { return this._consume().then(JSON.parse); }
  blob() { return this._consume().then(t => new Blob([t], { type: this.headers.get('content-type') || '' })); }
  arrayBuffer() { return this._consume().then(t => new TextEncoder().encode(t).buffer); }
  formData() { return this._consume().then(t => { const f = new FormData(); for (const [k, v] of new URLSearchParams(t)) f.append(k, v); return f; }); }
  clone() { return new Response(this._body, this); }
  static json(data, init = {}) { const r = new Response(JSON.stringify(data), init); r.headers.set('content-type', 'application/json'); return r; }
  static error() { const r = new Response(null, { status: 0 }); r.type = 'error'; return r; }
  static redirect(url, status = 302) { return new Response(null, { status, headers: { location: String(url) } }); }
}
g.Response = Response;

class Request {
  constructor(input, init = {}) {
    const base = input instanceof Request ? input : null;
    this.url = base ? base.url : new URL(String(input), N.page('url')).href;
    this.method = String(init.method || (base ? base.method : 'GET')).toUpperCase();
    this.headers = new Headers(init.headers || (base ? base.headers : undefined));
    this.credentials = init.credentials || (base ? base.credentials : 'same-origin');
    this.mode = init.mode || 'cors';
    this.signal = init.signal || (base ? base.signal : null);
    hidden(this, '_body', init.body !== undefined ? init.body : base ? base._body : null);
  }
  clone() { return new Request(this); }
  text() { return Promise.resolve(encodeBody(this._body)[0] || ''); }
  json() { return this.text().then(JSON.parse); }
}
g.Request = Request;

// Requests run in the page's background threads; results come back
// through __vireo.fetchDone.
let fetchId = 0;
const fetches = new Map();
function startRequest(method, url, headers, body, credentials, done) {
  const id = ++fetchId;
  fetches.set(id, done);
  N.fetch(id, method, url, headers, body, credentials);
  return id;
}
g.fetch = (input, init = {}) => new Promise((resolve, reject) => {
  let request;
  try { request = new Request(input, init); } catch (e) { reject(new TypeError('Failed to fetch: invalid URL')); return; }
  if (request.signal && request.signal.aborted) { reject(request.signal.reason); return; }
  const [body, contentType] = encodeBody(request._body);
  if (body !== null && contentType && !request.headers.has('content-type')) request.headers.set('content-type', contentType);
  let finished = false;
  const id = startRequest(request.method, request.url, [...request.headers], body, request.credentials, result => {
    if (finished) return;
    finished = true;
    if (result.error) { reject(new TypeError('Failed to fetch: ' + result.error)); return; }
    resolve(new Response(result.body, { status: result.status, statusText: result.statusText, headers: result.headers,
      url: result.url, redirected: result.url !== request.url }));
  });
  if (request.signal) request.signal.addEventListener('abort', () => {
    if (finished) return;
    finished = true;
    fetches.delete(id);
    reject(request.signal.reason);
  });
});

g.XMLHttpRequest = class XMLHttpRequest extends EventTarget {
  constructor() {
    super();
    Object.assign(this, { readyState: 0, status: 0, statusText: '', responseText: '', responseURL: '', responseType: '', timeout: 0,
      withCredentials: false, upload: new EventTarget() });
    hidden(this, '_headers', []);
    hidden(this, '_responseHeaders', []);
    hidden(this, '_id', 0);
    for (const type of ['readystatechange', 'load', 'error', 'abort', 'loadend', 'loadstart', 'progress', 'timeout'])
      if (!('on' + type in this)) this['on' + type] = null;
  }
  _fire(type) {
    const e = type === 'readystatechange' ? new Event(type) : new ProgressEvent(type, { loaded: this.responseText.length, total: this.responseText.length });
    const handler = this['on' + type];
    if (typeof handler === 'function') { try { handler.call(this, e); } catch (err) { report(err); } }
    this.dispatchEvent(e);
  }
  _state(n) { this.readyState = n; this._fire('readystatechange'); }
  open(method, url) {
    hidden(this, '_method', String(method).toUpperCase());
    hidden(this, '_url', new URL(String(url), N.page('url')).href);
    this._headers = [];
    this._state(1);
  }
  setRequestHeader(name, value) { this._headers.push([String(name), String(value)]); }
  getResponseHeader(name) {
    const v = this._responseHeaders.filter(h => h[0] === String(name).toLowerCase()).map(h => h[1]);
    return v.length ? v.join(', ') : null;
  }
  getAllResponseHeaders() { return this._responseHeaders.map(([k, v]) => k + ': ' + v + '\r\n').join(''); }
  overrideMimeType() {}
  get response() {
    if (this.readyState !== 4) return this.responseType === '' || this.responseType === 'text' ? '' : null;
    if (this.responseType === 'json') { try { return JSON.parse(this.responseText); } catch (e) { return null; } }
    if (this.responseType === 'arraybuffer') return new TextEncoder().encode(this.responseText).buffer;
    if (this.responseType === 'blob') return new Blob([this.responseText]);
    return this.responseText;
  }
  get responseXML() { return null; }
  send(body) {
    const [text, contentType] = encodeBody(body);
    const headers = [...this._headers];
    if (text !== null && contentType && !headers.some(h => h[0].toLowerCase() === 'content-type')) headers.push(['content-type', contentType]);
    this._fire('loadstart');
    this._id = startRequest(this._method, this._url, headers, text, this.withCredentials ? 'include' : 'same-origin', result => {
      if (this.readyState === 0) return; // aborted
      if (result.error) {
        this.status = 0;
        this._state(4);
        this._fire('error');
        this._fire('loadend');
        return;
      }
      this.status = result.status;
      this.statusText = result.statusText;
      this.responseURL = result.url;
      this._responseHeaders = result.headers;
      this._state(2);
      this.responseText = result.body;
      this._state(3);
      this._state(4);
      this._fire('load');
      this._fire('loadend');
    });
  }
  abort() {
    fetches.delete(this._id);
    if (this.readyState > 0 && this.readyState < 4) { this.readyState = 0; this._fire('abort'); this._fire('loadend'); }
  }
};
Object.assign(g.XMLHttpRequest, { UNSENT: 0, OPENED: 1, HEADERS_RECEIVED: 2, LOADING: 3, DONE: 4 });

// ------------------------------------------------- hooks the page calls
const byHandle = h => h === N.page('document') ? document : wrap(h);
Object.defineProperty(g, '__vireo', { value: {
  dispatch(h, type) {
    const target = byHandle(h);
    if (!target) return 1;
    const init = { bubbles: true, cancelable: true };
    const e = type === 'click' || type === 'dblclick' ? new MouseEvent(type, init)
      : type === 'submit' ? new SubmitEvent(type, init)
      : type === 'input' ? new InputEvent(type, { bubbles: true })
      : new Event(type, init);
    e.isTrusted = true;
    return dispatch(target, e) ? 1 : 0;
  },
  dispatchOnly(h, type) {
    const target = h ? byHandle(h) : g;
    const e = new Event(type);
    e.isTrusted = true;
    return dispatch(target, e) ? 1 : 0;
  },
  readyState(_, state) {
    readyState = state;
    dispatch(document, new Event('readystatechange'));
    if (state === 'interactive') dispatch(document, new Event('DOMContentLoaded', { bubbles: true }));
    if (state === 'complete') {
      dispatch(g, new Event('load'));
      dispatch(g, new Event('pageshow'));
    }
    return 0;
  },
  setCurrentScript(h) { currentScript = h ? wrap(h) : null; return 0; },
  layoutChanged() { if (resizeObservers.size) checkResizes(); return 0; },
  fetchDone(id, json) {
    const done = fetches.get(id);
    if (!done) return 0;
    fetches.delete(id);
    done(JSON.parse(json));
    return 1;
  },
  runTimers() {
    const now = performance.now();
    const due = [...timers].filter(([, t]) => t.due <= now).sort((a, b) => a[1].due - b[1].due);
    let ran = 0;
    for (const [id, t] of due) {
      if (!timers.has(id)) continue;
      if (t.interval === null) timers.delete(id);
      else t.due = now + t.interval;
      try { t.fn(...t.args); } catch (e) { report(e); }
      ++ran;
    }
    return ran;
  },
  nextTimer() {
    if (timers.size === 0) return -1;
    let next = Infinity;
    for (const t of timers.values()) next = Math.min(next, t.due);
    return Math.max(0, next - performance.now());
  },
} });
})();
)JS";

} // namespace talon::script
