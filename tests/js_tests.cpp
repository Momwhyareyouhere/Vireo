// Tests for the JavaScript engine: language features and built-ins.
#include "Test.h"

#include "talon/js/Builtins.h"
#include "talon/js/Realm.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

// Runs a script and renders its completion value like console.log would.
std::string run(js::Realm& realm, const std::string& source)
{
    auto result = realm.evaluate(source, "test");
    if (!result)
        return "ERROR " + result.error();
    try {
        return js::builtins::inspect(realm, *result, 1);
    } catch (js::ThrowException&) {
        return "ERROR (while printing)";
    }
}

void check(js::Realm& realm, const std::string& source, const std::string& expected)
{
    expectEqual(source, run(realm, source), expected);
}

} // namespace

int main()
{
    js::Realm realm;
    std::string logged;
    realm.console = [&](std::string_view, std::string_view text) { logged += std::string(text) + "\n"; };

    // --- Basics ---
    check(realm, "1 + 2 * 3", "7");
    check(realm, "'a' + 1 + 2", "'a12'");
    check(realm, "1 + 2 + 'a'", "'3a'");
    check(realm, "10 / 4", "2.5");
    check(realm, "2 ** 10", "1024");
    check(realm, "7 % 3", "1");
    check(realm, "0.1 + 0.2", "0.30000000000000004");
    check(realm, "1e21", "1e+21");
    check(realm, "1 / 3", "0.3333333333333333");
    check(realm, "-0.0000001", "-1e-7");
    check(realm, "123456789012", "123456789012");
    check(realm, "1 / 0", "Infinity");
    check(realm, "typeof null", "'object'");
    check(realm, "typeof undeclaredThing", "'undefined'");
    check(realm, "typeof function() {}", "'function'");
    check(realm, "null == undefined", "true");
    check(realm, "null === undefined", "false");
    check(realm, "'5' == 5", "true");
    check(realm, "NaN === NaN", "false");
    check(realm, "[1] == 1", "true");
    check(realm, "5 > 3 && 3 > 1", "true");
    check(realm, "'b' > 'a'", "true");
    check(realm, "null ?? 'default'", "'default'");
    check(realm, "0 || 'x'", "'x'");
    check(realm, "0 ?? 'x'", "0");
    check(realm, "~5", "-6");
    check(realm, "-1 >>> 28", "15");
    check(realm, "1 << 31", "-2147483648");
    check(realm, "void 0", "undefined");
    check(realm, "'abc'.length", "3");
    check(realm, "'h\\u00e9llo'.length", "5");
    check(realm, "'\\u{1F600}'.length", "2");

    // --- Variables, scope, closures ---
    check(realm, "var a = 1; { let a = 2; } a", "1");
    check(realm, "let counter = (() => { let n = 0; return () => ++n; })(); counter(); counter()", "2");
    check(realm, "const fns = []; for (let i = 0; i < 3; i++) fns.push(() => i); fns.map(f => f())", "[ 0, 1, 2 ]");
    check(realm, "var vfns = []; for (var j = 0; j < 3; j++) vfns.push(() => j); vfns.map(f => f())", "[ 3, 3, 3 ]");
    check(realm, "hoisted(); function hoisted() { return 'ok' }", "'ok'");
    check(realm, "typeof laterVar; var laterVar = 1; typeof laterVar", "'number'");
    check(realm, "const k = 1; k = 2", "ERROR TypeError: Assignment to constant variable 'k' (test:1)");
    check(realm, "nope", "ERROR ReferenceError: nope is not defined (test:1)");
    check(realm, "(function f(n) { return n <= 1 ? 1 : n * f(n - 1); })(10)", "3628800");
    check(realm, "function sum(...xs) { return xs.reduce((a, b) => a + b, 0) } sum(1, 2, 3, 4)", "10");
    check(realm, "function def(a, b = a * 2) { return a + b } def(3)", "9");
    check(realm, "function args() { return arguments.length } args(1, 2, 3)", "3");
    check(realm, "var self = { name: 'x', get() { return () => this.name } }; self.get()()", "'x'");
    check(realm, "globalThis.topVar = 5; topVar", "5");
    check(realm, "var declaredOnWindow = 7; globalThis.declaredOnWindow", "7");

    // --- Control flow ---
    check(realm, "let s = 0; for (let i = 0; i < 10; i++) { if (i % 2) continue; if (i > 6) break; s += i; } s", "12");
    check(realm, "let w = 0; while (w < 5) w++; w", "5");
    check(realm, "let d = 0; do { d++ } while (d < 3); d", "3");
    check(realm, "outer: for (let i = 0; i < 3; i++) { for (let j = 0; j < 3; j++) { if (j == 1) continue outer; if (i == 2) break outer; } } 'done'", "'done'");
    check(realm, "function sw(x) { switch (x) { case 1: return 'one'; case 2: case 3: return 'few'; default: return 'many' } } [sw(1), sw(3), sw(9)]",
          "[ 'one', 'few', 'many' ]");
    check(realm, "let fall = []; switch (1) { case 1: fall.push(1); case 2: fall.push(2); break; case 3: fall.push(3) } fall", "[ 1, 2 ]");
    check(realm, "let keys = []; for (const k in { a: 1, b: 2 }) keys.push(k); keys", "[ 'a', 'b' ]");
    check(realm, "let vals = []; for (const v of [10, 20]) vals.push(v); vals", "[ 10, 20 ]");
    check(realm, "let chars = []; for (const c of 'hé') chars.push(c); chars", "[ 'h', 'é' ]");
    check(realm, "try { throw new Error('boom') } catch (e) { e.message }", "'boom'");
    check(realm, "let order = []; function f() { try { return 'try' } finally { order.push('finally') } } [f(), order]", "[ 'try', [ 'finally' ] ]");
    check(realm, "try { null.x } catch (e) { e instanceof TypeError }", "true");
    check(realm, "try { undefinedFunction() } catch ({ name, message }) { name }", "'ReferenceError'");

    // --- Objects, destructuring, spread ---
    check(realm, "const o = { a: 1, b: { c: 2 } }; o.b.c + o['a']", "3");
    check(realm, "const { a, b: { c }, d = 4, ...rest } = { a: 1, b: { c: 2 }, e: 5, f: 6 }; [a, c, d, rest]", "[ 1, 2, 4, { e: 5, f: 6 } ]");
    check(realm, "const [x, , y = 3, ...zs] = [1, 2, undefined, 4, 5]; [x, y, zs]", "[ 1, 3, [ 4, 5 ] ]");
    check(realm, "let p = 1, q = 2; [p, q] = [q, p]; [p, q]", "[ 2, 1 ]");
    check(realm, "const key = 'dyn'; ({ [key + 1]: true })", "{ dyn1: true }");
    check(realm, "({ ...{ a: 1 }, b: 2, ...[3] })", "{ 0: 3, a: 1, b: 2 }");
    check(realm, "[...'ab', ...[1, 2]]", "[ 'a', 'b', 1, 2 ]");
    check(realm, "Math.max(...[1, 5, 3])", "5");
    check(realm, "const g = { _v: 1, get v() { return this._v * 10 }, set v(x) { this._v = x } }; g.v = 5; g.v", "50");
    check(realm, "const chain = { a: null }; [chain?.a?.b, chain.x?.y.z, chain.a?.()]", "[ undefined, undefined, undefined ]");
    check(realm, "delete ({ a: 1 }).a", "true");
    check(realm, "'a' in { a: 1 }", "true");
    check(realm, "`sum: ${1 + 2}, nested: ${`in${'ner'}`}`", "'sum: 3, nested: inner'");
    check(realm, "function tag(s, ...v) { return s.raw.join('|') + v.join(',') } tag`a${1}b${2}c`", "'a|b|c1,2'");

    // --- Classes ---
    check(realm,
          "class Animal { constructor(name) { this.name = name } speak() { return this.name + ' makes a sound' } static create(n) { return new this(n) } }"
          "class Dog extends Animal { speak() { return super.speak() + ' (woof)' } }"
          "Dog.create('Rex').speak()",
          "'Rex makes a sound (woof)'");
    check(realm, "class Counter { count = 0; static instances = 0; inc() { return ++this.count } } const ctr = new Counter(); ctr.inc(); ctr.inc()", "2");
    check(realm, "class P { #secret = 42; reveal() { return this.#secret } } new P().reveal()", "42");
    check(realm, "class Base { constructor() { this.kind = 'base' } } class Derived extends Base { constructor() { super(); this.extra = true } } new Derived()",
          "{ kind: 'base', extra: true }");
    check(realm, "class E extends Error { constructor(m) { super(m); this.name = 'E' } } const err = new E('bad'); [err instanceof Error, err.message, String(err)]",
          "[ true, 'bad', 'E: bad' ]");
    check(realm, "class NoNew {} ; NoNew()", "ERROR TypeError: Class constructor NoNew cannot be invoked without 'new' (test:1)");
    check(realm, "class A2 { get x() { return 1 } } Object.keys(new A2())", "[]");
    check(realm, "function Old(x) { this.x = x } Old.prototype.double = function() { return this.x * 2 }; new Old(21).double()", "42");

    // --- Built-ins: Array ---
    check(realm, "[3, 1, 2].sort()", "[ 1, 2, 3 ]");
    check(realm, "[10, 9, 1].sort()", "[ 1, 10, 9 ]");
    check(realm, "[10, 9, 1].sort((a, b) => a - b)", "[ 1, 9, 10 ]");
    check(realm, "[1, 2, 3].map(x => x * 2).filter(x => x > 2)", "[ 4, 6 ]");
    check(realm, "[1, 2, 3, 4].slice(1, -1)", "[ 2, 3 ]");
    check(realm, "const sp = [1, 2, 3, 4]; [sp.splice(1, 2, 'a'), sp]", "[ [ 2, 3 ], [ 1, 'a', 4 ] ]");
    check(realm, "[1, [2, [3, [4]]]].flat(2)", "[ 1, 2, 3, [ 4 ] ]");
    check(realm, "[1, 2, 3].includes(2) && [NaN].includes(NaN) && [NaN].indexOf(NaN) === -1", "true");
    check(realm, "Array.from({ length: 3 }, (_, i) => i * i)", "[ 0, 1, 4 ]");
    check(realm, "Array.from(new Set([1, 1, 2]))", "[ 1, 2 ]");
    check(realm, "[1, 2, 3].join('-') + [null, undefined, 1].join()", "'1-2-3,,1'");
    check(realm, "String([1, [2, 3]])", "'1,2,3'");
    check(realm, "[...[1, 2].entries()]", "[ [ 0, 1 ], [ 1, 2 ] ]");
    check(realm, "const arr = [1]; arr[3] = 4; [arr.length, arr[2]]", "[ 4, undefined ]");
    check(realm, "const tr = [1, 2, 3]; tr.length = 1; tr", "[ 1 ]");
    check(realm, "[5, 1, 4].reduce((a, b) => a + b)", "10");
    check(realm, "[1, 2, 3].find(x => x > 1) + [1, 2, 3].findIndex(x => x > 5)", "1");
    check(realm, "Array.isArray([]) && !Array.isArray({})", "true");
    check(realm, "new Array(3).length", "3");

    // --- Built-ins: String ---
    check(realm, "'Hello World'.toUpperCase()", "'HELLO WORLD'");
    check(realm, "'Ünïcödé'.toLowerCase()", "'ünïcödé'");
    check(realm, "'  padded  '.trim() + '|'", "'padded|'");
    check(realm, "'a,b,,c'.split(',')", "[ 'a', 'b', '', 'c' ]");
    check(realm, "'abc'.split('')", "[ 'a', 'b', 'c' ]");
    check(realm, "'hello'.slice(-3, -1) + 'hello'.substring(3, 1)", "'llel'");
    check(realm, "'5'.padStart(3, '0') + 'x'.repeat(3)", "'005xxx'");
    check(realm, "'aaa'.replace('a', 'b') + 'aaa'.replaceAll('a', 'c')", "'baaccc'");
    check(realm, "'price: $1'.replace('$1', '[$&]')", "'price: [$1]'");
    check(realm, "'abc'.charCodeAt(1) + 'é'.codePointAt(0)", "331");
    check(realm, "String.fromCharCode(72, 105) + String.fromCodePoint(0x1F600).length", "'Hi2'");
    check(realm, "'éa'.indexOf('a')", "1");
    check(realm, "'abc'.at(-1) + 'abc'[0]", "'ca'");
    check(realm, "'Straße'.startsWith('Str') && 'file.txt'.endsWith('.txt')", "true");

    // --- Built-ins: Number, Math ---
    check(realm, "(255).toString(16) + (0.5).toString(2)", "'ff0.1'");
    check(realm, "(3.14159).toFixed(2)", "'3.14'");
    check(realm, "(1234567.891).toLocaleString()", "'1,234,567.891'");
    check(realm, "parseInt('42px') + parseFloat('3.5em') + parseInt('0x1F')", "76.5");
    check(realm, "Number('12') + Number('') + Number(' 7 ')", "19");
    check(realm, "isNaN(Number('abc')) && Number.isInteger(5)", "true");
    check(realm, "Math.round(2.5) + Math.round(-2.5) + Math.floor(-1.5)", "-1");
    check(realm, "Math.max() === -Infinity && Math.min(1, NaN) !== Math.min(1, NaN)", "true");
    check(realm, "const rnd = Math.random(); rnd >= 0 && rnd < 1", "true");

    // --- Built-ins: JSON ---
    check(realm, "JSON.stringify({ a: [1, 'two', true, null], b: undefined, c: () => 1 })", "'{\"a\":[1,\"two\",true,null]}'");
    check(realm, "JSON.stringify({ a: 1, b: [1, 2] }, null, 2)", "'{\\n  \"a\": 1,\\n  \"b\": [\\n    1,\\n    2\\n  ]\\n}'");
    check(realm, "JSON.parse('{\"x\": [1, 2.5, \"s\\\\u00e9\"], \"y\": {\"z\": null}}')", "{ x: [ 1, 2.5, 'sé' ], y: { z: null } }");
    check(realm, "JSON.parse('[1,]')", "ERROR SyntaxError: Unexpected token in JSON at position 3 (test:1)");
    check(realm, "const cyc = {}; cyc.self = cyc; try { JSON.stringify(cyc) } catch (e) { e.message }", "'Converting circular structure to JSON'");
    check(realm, "JSON.stringify(new Date(0))", "'\"1970-01-01T00:00:00.000Z\"'");
    check(realm, "JSON.stringify({ toJSON() { return 'custom' } })", "'\"custom\"'");

    // --- Built-ins: Map, Set, Symbol, Object ---
    check(realm, "const m = new Map([[1, 'one']]); m.set('k', 'v').set(1, 'uno'); [m.size, m.get(1), m.has('k'), [...m.keys()]]",
          "[ 2, 'uno', true, [ 1, 'k' ] ]");
    check(realm, "const st = new Set([1, 2, 2, 3]); st.delete(2); [...st]", "[ 1, 3 ]");
    check(realm, "const sym = Symbol('id'); const so = { [sym]: 1, x: 2 }; [Object.keys(so), so[sym], sym.toString()]", "[ [ 'x' ], 1, 'Symbol(id)' ]");
    check(realm, "const it = { from: 1, to: 3, [Symbol.iterator]() { let n = this.from, to = this.to; return { next: () => n <= to ? { value: n++, done: false } : { value: undefined, done: true } } } }; [...it]",
          "[ 1, 2, 3 ]");
    check(realm, "Object.entries({ a: 1, b: 2 })", "[ [ 'a', 1 ], [ 'b', 2 ] ]");
    check(realm, "Object.assign({}, { a: 1 }, { b: 2 })", "{ a: 1, b: 2 }");
    check(realm, "const fz = Object.freeze({ a: 1 }); fz.a = 2; fz.a", "1");
    check(realm, "const dp = {}; Object.defineProperty(dp, 'hidden', { value: 1 }); [dp.hidden, Object.keys(dp)]", "[ 1, [] ]");
    check(realm, "Object.prototype.toString.call([]) + Object.prototype.toString.call(null)", "'[object Array][object Null]'");
    check(realm, "Object.getPrototypeOf([]) === Array.prototype", "true");
    check(realm, "const proto = { hi() { return 'hi ' + this.n } }; const child = Object.create(proto); child.n = 'x'; child.hi()", "'hi x'");
    check(realm, "({ 2: 'b', 1: 'a', z: 'z' })", "{ 1: 'a', 2: 'b', z: 'z' }");

    // --- Built-ins: functions, Date, misc ---
    check(realm, "function greet(g) { return g + ', ' + this.name } greet.call({ name: 'Ann' }, 'Hi') + greet.apply({ name: 'Bo' }, ['Yo'])", "'Hi, AnnYo, Bo'");
    check(realm, "const bound = function(a, b) { return this.x + a + b }.bind({ x: 1 }, 2); bound(3)", "6");
    check(realm, "new Function('a', 'b', 'return a * b')(6, 7)", "42");
    check(realm, "eval('1 + 1')", "2");
    check(realm, "new Date(Date.UTC(2020, 0, 15, 10, 30)).toISOString()", "'2020-01-15T10:30:00.000Z'");
    check(realm, "new Date('2021-03-04T05:06:07Z').getTime()", "1614834367000");
    check(realm, "typeof Date.now()", "'number'");
    check(realm, "encodeURIComponent('a b&c/é') + decodeURIComponent('%E2%9C%93')", "'a%20b%26c%2F%C3%A9✓'");
    check(realm, "isFinite('12') && !isFinite(Infinity)", "true");

    // --- Regular expressions ---
    check(realm, "/a+b/.test('xaaab')", "true");
    check(realm, "/^\\d{3}-\\d{4}$/.test('555-1234') && !/^\\d{3}$/.test('12')", "true");
    check(realm, "'2024-01-15'.match(/(\\d+)-(\\d+)-(\\d+)/).slice(1)", "[ '2024', '01', '15' ]");
    check(realm, "'a1b22c333'.match(/\\d+/g)", "[ '1', '22', '333' ]");
    check(realm, "'Hello World'.replace(/o/g, '0')", "'Hell0 W0rld'");
    check(realm, "'John Smith'.replace(/(\\w+)\\s(\\w+)/, '$2, $1')", "'Smith, John'");
    check(realm, "'abc'.replace(/b/, m => m.toUpperCase())", "'aBc'");
    check(realm, "'a, b,c ,d'.split(/\\s*,\\s*/)", "[ 'a', 'b', 'c', 'd' ]");
    check(realm, "'a1b2c'.split(/(\\d)/)", "[ 'a', '1', 'b', '2', 'c' ]");
    check(realm, "'abc'.split(/(?:)/)", "[ 'a', 'b', 'c' ]");
    check(realm, "/HELLO/i.test('say hello')", "true");
    check(realm, "'line1\\nline2'.match(/^line2$/m)[0]", "'line2'");
    check(realm, "/a.c/.test('a\\nc') + ' ' + /a.c/s.test('a\\nc')", "'false true'");
    check(realm, "const named = /(?<year>\\d{4})-(?<month>\\d{2})/.exec('on 2023-07'); [named.groups.year, named.groups.month, named.index]",
          "[ '2023', '07', 3 ]");
    check(realm, "'price: 30 dollars'.replace(/(?<n>\\d+)/, '[$<n>]')", "'price: [30] dollars'");
    check(realm, "/(\\w)\\1/.test('hello') && !/(\\w)\\1/.test('abc')", "true");
    check(realm, "'foobar'.match(/foo(?=bar)/)[0] + 'foobaz'.search(/foo(?!bar)/)", "'foo0'");
    check(realm, "'$10 $20'.match(/(?<=\\$)\\d+/g)", "[ '10', '20' ]");
    check(realm, "'aaa'.match(/a+?/)[0] + 'aaa'.match(/a{2}/)[0]", "'aaa'");
    check(realm, "'<b>x</b><b>y</b>'.match(/<b>.*?<\\/b>/g)", "[ '<b>x</b>', '<b>y</b>' ]");
    check(realm, "const gre = /o/g; [gre.exec('foo').index, gre.lastIndex, gre.exec('foo').index, gre.exec('foo')]", "[ 1, 2, 2, null ]");
    check(realm, "[...'a1b2'.matchAll(/[a-z](\\d)/g)].map(m => m[1])", "[ '1', '2' ]");
    check(realm, "/[^a-c]/.test('abc') + ' ' + /[\\w.-]+@[\\w-]+\\.\\w+/.test('me.x@ex-ample.com')", "'false true'");
    check(realm, "'café'.match(/\\bcaf./)[0]", "'café'");
    check(realm, "'x'.repeat(10000).replace(/x+$/, 'y')", "'y'");
    check(realm, "String(/a\\/b/gi) + new RegExp('\\\\d', 'g').source", "'/a\\\\/b/gi\\\\d'");
    check(realm, "new RegExp('(')", "ERROR SyntaxError: Invalid regular expression: /(/: Missing ')' (test:1)");
    check(realm, "'tel: 555'.replace(/\\D/g, '')", "'555'");

    // --- Promises, async/await, generators ---
    run(realm, "var order = []; Promise.resolve(1).then(v => order.push('then ' + v)); order.push('sync');");
    check(realm, "order", "[ 'sync', 'then 1' ]");
    run(realm, "var chained; Promise.resolve(2).then(v => v * 10).then(v => { throw new Error('at ' + v) }).catch(e => e.message).finally(() => {}).then(m => chained = m)");
    check(realm, "chained", "'at 20'");
    run(realm, "var executorOut; new Promise((resolve, reject) => reject(new TypeError('nope'))).then(null, e => executorOut = e.name)");
    check(realm, "executorOut", "'TypeError'");
    run(realm, "var allOut; Promise.all([1, Promise.resolve(2), new Promise(r => r(3))]).then(v => allOut = v)");
    check(realm, "allOut", "[ 1, 2, 3 ]");
    run(realm, "var settled; Promise.allSettled([Promise.reject('x'), 1]).then(v => settled = v.map(s => s.status))");
    check(realm, "settled", "[ 'rejected', 'fulfilled' ]");
    run(realm, "var raced; Promise.race([new Promise(() => {}), Promise.resolve('fast')]).then(v => raced = v)");
    check(realm, "raced", "'fast'");
    run(realm, "var anyOut; Promise.any([Promise.reject(1), Promise.resolve('ok')]).then(v => anyOut = v)");
    check(realm, "anyOut", "'ok'");
    run(realm, "var thenable; Promise.resolve({ then(res) { res('from thenable') } }).then(v => thenable = v)");
    check(realm, "thenable", "'from thenable'");
    run(realm, "var micro = []; queueMicrotask(() => micro.push('micro')); micro.push('script')");
    check(realm, "micro", "[ 'script', 'micro' ]");
    run(realm,
        "var asyncLog = [];"
        "async function twice(x) { asyncLog.push('start ' + x); const a = await x; asyncLog.push('after await'); const b = await Promise.resolve(a * 2); return a + b }"
        "twice(5).then(v => asyncLog.push('result ' + v)); asyncLog.push('sync after call')");
    check(realm, "asyncLog", "[ 'start 5', 'sync after call', 'after await', 'result 15' ]");
    run(realm, "var caught; (async () => { try { await Promise.reject(new Error('async boom')) } catch (e) { caught = e.message } })()");
    check(realm, "caught", "'async boom'");
    run(realm, "var rejectedAsync; (async () => { throw new RangeError('r') })().catch(e => rejectedAsync = e.name)");
    check(realm, "rejectedAsync", "'RangeError'");
    run(realm, "var loopTotal = 0; (async () => { for (let i = 1; i <= 100; i++) loopTotal += await i })()");
    check(realm, "loopTotal", "5050");
    run(realm, "var nested; const inner = async x => (await x) + 1; (async () => { nested = await inner(await inner(1)) })()");
    check(realm, "nested", "3");
    run(realm, "var methodOut; class Svc { async get() { return this.v } constructor() { this.v = 'm' } } new Svc().get().then(v => methodOut = v)");
    check(realm, "methodOut", "'m'");
    check(realm, "function* count() { let i = 0; while (i < 3) yield i++; return 'end' } [...count()]", "[ 0, 1, 2 ]");
    check(realm, "function* echo() { const x = yield 'first'; yield 'got ' + x } const ge = echo(); [ge.next().value, ge.next('hi').value, ge.next().done]",
          "[ 'first', 'got hi', true ]");
    check(realm, "function* innerGen() { yield 1; yield 2 } function* outerGen() { yield 0; yield* innerGen(); yield 3 } [...outerGen()]", "[ 0, 1, 2, 3 ]");
    check(realm, "function* gen2() { try { yield 1 } catch (e) { yield 'caught ' + e } } const g2 = gen2(); g2.next(); g2.throw('err').value", "'caught err'");
    check(realm, "function* gen3() { yield 1; yield 2 } const g3 = gen3(); g3.next(); [g3.return(9), g3.next()]",
          "[ { value: 9, done: true }, { value: undefined, done: true } ]");
    check(realm, "const fibs = { *[Symbol.iterator]() { let [a, b] = [0, 1]; for (;;) { yield a; [a, b] = [b, a + b] } } }; const firstFibs = []; for (const f of fibs) { if (f > 20) break; firstFibs.push(f) } firstFibs",
          "[ 0, 1, 1, 2, 3, 5, 8, 13 ]");
    check(realm, "class Tree { constructor(...v) { this.v = v } *[Symbol.iterator]() { yield* this.v } } Array.from(new Tree(1, 2))", "[ 1, 2 ]");
    {
        // A paused async function keeps what it holds across a collection.
        run(realm, "var resumeLater; var keptResult; (async () => { const kept = [{ deep: 'value' }]; await new Promise(r => resumeLater = r); keptResult = kept[0].deep })()");
        for (int i = 0; i < 3; ++i) {
            run(realm, "for (let i = 0; i < 2000; i++) ({ junk: [i] })");
            realm.collectGarbage();
        }
        run(realm, "resumeLater()");
        check(realm, "keptResult", "'value'");
        run(realm, "var argKept; async function holdArgs(a, b) { await null; argKept = a.x + b.x } holdArgs({ x: 1 }, { x: 2 })");
        realm.collectGarbage();
        run(realm, "0");
        check(realm, "argKept", "3");
        // Never-resumed coroutines are freed (their stacks unwound).
        run(realm, "for (let i = 0; i < 200; i++) (async () => { await new Promise(() => {}) })()");
        size_t heapBefore = realm.heapSize();
        realm.collectGarbage();
        expect("abandoned async functions are collected", realm.heapSize() < heapBefore);
    }
    {
        std::string errors;
        js::Realm unhandled;
        unhandled.console = [&](std::string_view level, std::string_view text) {
            if (level == "error")
                errors += std::string(text);
        };
        unhandled.evaluate("Promise.reject(new Error('nobody listens'))", "u");
        expect("unhandled rejections are reported", errors.find("Uncaught (in promise)") != std::string::npos && errors.find("nobody listens") != std::string::npos);
    }

    // --- Errors and limits ---
    check(realm, "function deep() { return deep() } try { deep() } catch (e) { e instanceof RangeError }", "true");
    check(realm, "let x = ", "ERROR SyntaxError: unexpected end of input (test:1)");
    check(realm, "throw 'plain'", "ERROR Uncaught plain (test:1)");
    {
        js::Realm slow;
        slow.timeLimit = std::chrono::milliseconds(100);
        auto result = slow.evaluate("while (true) {}", "loop");
        expect("infinite loops are stopped", !result && result.error().find("stopped") != std::string::npos);
        expectEqual("the realm still works after", run(slow, "1 + 1"), "2");
    }

    // --- console and garbage collection ---
    run(realm, "console.log('hello', 1, [1, 2], { a: 'b' })");
    expectEqual("console.log", logged, "hello 1 [ 1, 2 ] { a: 'b' }\n");
    size_t before = realm.heapSize();
    run(realm, "for (let i = 0; i < 1000; i++) { ({ garbage: [i] }) }");
    realm.collectGarbage();
    expect("garbage is collected", realm.heapSize() < before + 500);
    check(realm, "const keep = { alive: [1, 2, 3] }; keep.alive.length", "3");
    realm.collectGarbage();
    check(realm, "keep.alive[2]", "3");

    return test::summary("js");
}
