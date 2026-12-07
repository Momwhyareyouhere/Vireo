// Page scripts: the DOM API as JavaScript sees it, and pages re-rendering
// after scripts change them.
#include "Test.h"

#include <filesystem>
#include <thread>

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "talon/Page.h"

using namespace talon;
using test::expect;
using test::expectEqual;

namespace {

class FixedFont final : public layout::Font {
public:
    float measure(std::string_view text) const override { return static_cast<float>(text.size()) * 8; }
    float ascent() const override { return 12.8f; }
    float descent() const override { return 3.2f; }
    float lineSpacing() const override { return 20; }
    float size() const override { return 16; }
};

class FixedFonts final : public layout::FontProvider {
public:
    const layout::Font& font(const layout::FontDescription&) override { return m_font; }

private:
    FixedFont m_font;
};

FixedFonts fonts;

std::unique_ptr<Page> pageFrom(const std::string& html)
{
    net::Response response;
    response.url = *net::URL::parse("https://test.example/dir/page.html?q=1#top");
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = "<!doctype html><html><head><title>T</title></head><body style='margin:0'>" + html;
    return Page::fromResponse(std::move(response), fonts, { 800, 600 }, Page::Subresources::None);
}

// Evaluates an expression in a page, rendered like console.log.
std::string eval(Page& page, const std::string& source)
{
    auto result = page.evaluateScript(source);
    return result ? *result : "ERROR " + result.error();
}

// A small HTTP server for fetch tests. Paths:
//   /data.json   JSON (same origin as the page)
//   /open        readable from any origin (Access-Control-Allow-Origin: *)
//   /closed      no CORS headers
//   /echo        echoes method, a header and the body; allows PUT after a preflight
class FetchServer {
public:
    FetchServer()
    {
        m_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(m_fd, reinterpret_cast<sockaddr*>(&address), sizeof address);
        ::listen(m_fd, 16);
        socklen_t length = sizeof address;
        ::getsockname(m_fd, reinterpret_cast<sockaddr*>(&address), &length);
        port = ntohs(address.sin_port);
        m_thread = std::jthread([this](std::stop_token stop) {
            while (!stop.stop_requested()) {
                int client = ::accept(m_fd, nullptr, nullptr);
                if (client < 0)
                    return;
                std::string request;
                char buffer[4096];
                size_t headerEnd = std::string::npos, contentLength = 0;
                while (true) {
                    ssize_t n = ::recv(client, buffer, sizeof buffer, 0);
                    if (n <= 0)
                        break;
                    request.append(buffer, static_cast<size_t>(n));
                    if (headerEnd == std::string::npos && (headerEnd = request.find("\r\n\r\n")) != std::string::npos) {
                        size_t cl = request.find("Content-Length: ");
                        if (cl != std::string::npos && cl < headerEnd)
                            contentLength = std::stoul(request.substr(cl + 16));
                    }
                    if (headerEnd != std::string::npos && request.size() >= headerEnd + 4 + contentLength)
                        break;
                }
                std::string method = request.substr(0, request.find(' '));
                size_t pathStart = request.find(' ') + 1;
                std::string path = request.substr(pathStart, request.find(' ', pathStart) - pathStart);
                std::string body = headerEnd == std::string::npos ? "" : request.substr(headerEnd + 4);
                std::string lowerRequest = request; // header names are case-insensitive
                for (char& c : lowerRequest)
                    c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
                auto header = [&](std::string name) {
                    for (char& c : name)
                        c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
                    size_t at = lowerRequest.find("\r\n" + name + ": ");
                    if (at == std::string::npos || at > headerEnd)
                        return std::string();
                    size_t start = at + name.size() + 4;
                    return request.substr(start, request.find("\r\n", start) - start);
                };
                std::string extra, out;
                if (path == "/data.json") {
                    out = "{\"items\":[\"a\",\"b\"]}";
                    extra = "Content-Type: application/json\r\n";
                } else if (path == "/lib.js") {
                    out = "export const answer = 42; export default function greet(n) { return 'hi ' + n }";
                    extra = "Content-Type: text/javascript\r\n";
                } else if (path == "/nested/a.js") {
                    out = "import { answer } from '../lib.js'; export const doubled = answer * 2;";
                    extra = "Content-Type: text/javascript\r\n";
                } else if (path == "/open") {
                    out = "open data";
                    extra = "Access-Control-Allow-Origin: *\r\n";
                } else if (path == "/closed") {
                    out = "secret";
                } else if (path == "/echo") {
                    extra = "Access-Control-Allow-Origin: " + header("Origin") + "\r\nAccess-Control-Allow-Methods: PUT\r\nAccess-Control-Allow-Headers: x-test\r\n";
                    out = method + " " + header("X-Test") + " " + body;
                    if (method == "OPTIONS")
                        ++preflights;
                }
                std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(out.size()) + "\r\n" + extra + "Connection: close\r\n\r\n" + out;
                ::send(client, reply.data(), reply.size(), MSG_NOSIGNAL);
                ::close(client);
            }
        });
    }
    ~FetchServer()
    {
        m_thread.request_stop();
        ::shutdown(m_fd, SHUT_RDWR);
        ::close(m_fd);
    }
    int port = 0;
    std::atomic<int> preflights { 0 };

private:
    int m_fd = -1;
    std::jthread m_thread;
};

std::unique_ptr<Page> pageAt(const std::string& url, const std::string& html)
{
    net::Response response;
    response.url = *net::URL::parse(url);
    response.status = 200;
    response.headers.add("Content-Type", "text/html");
    response.body = "<!doctype html><body>" + html;
    return Page::fromResponse(std::move(response), fonts, { 800, 600 }, Page::Subresources::None);
}

std::string bodyText(Page& page) { return eval(page, "document.body.textContent"); }

} // namespace

int main()
{
    // --- Scripts run during load and change the page ---
    {
        auto page = pageFrom("<p id=greeting>Hello</p><script>document.getElementById('greeting').textContent = 'Hi from JS'</script>");
        expectEqual("script changed the text", eval(*page, "document.getElementById('greeting').textContent"), "'Hi from JS'");
        bool shown = false;
        for (const auto& item : page->displayList().items)
            shown = shown || item.text.find("Hi from JS") != std::string::npos;
        expect("the change is rendered", shown);
    }
    {
        auto page = pageFrom("<ul id=list></ul><script>"
                             "const list = document.getElementById('list');"
                             "for (const name of ['a', 'b', 'c']) { const li = document.createElement('li'); li.textContent = name; li.className = 'item'; list.appendChild(li) }"
                             "</script>");
        expectEqual("created elements", eval(*page, "document.querySelectorAll('#list li.item').length"), "3");
        expectEqual("their text", eval(*page, "[...document.querySelectorAll('li')].map(li => li.textContent).join()"), "'a,b,c'");
        expectEqual("innerHTML", eval(*page, "document.getElementById('list').innerHTML"),
                    "'<li class=\"item\">a</li><li class=\"item\">b</li><li class=\"item\">c</li>'");
    }

    // --- Querying and traversal ---
    auto page = pageFrom("<div id=main class='box big'><p class=intro>One <b>bold</b> word</p><p>Two</p><a href='other.html' data-user-id=7>link</a>"
                         "<input id=field value=start><input type=checkbox id=box checked><select id=sel><option>x<option value=y selected>Y</select></div>");
    Page& p = *page;
    expectEqual("getElementById + tagName", eval(p, "document.getElementById('main').tagName"), "'DIV'");
    expectEqual("querySelector", eval(p, "document.querySelector('.intro b').textContent"), "'bold'");
    expectEqual("children", eval(p, "document.getElementById('main').children.length"), "6");
    expectEqual("firstElementChild / nextElementSibling", eval(p, "document.querySelector('#main').firstElementChild.nextElementSibling.textContent"), "'Two'");
    expectEqual("parentNode", eval(p, "document.querySelector('b').parentNode.className"), "'intro'");
    expectEqual("closest", eval(p, "document.querySelector('b').closest('div').id"), "'main'");
    expectEqual("matches", eval(p, "document.querySelector('p').matches('.intro')"), "true");
    expectEqual("getElementsByTagName", eval(p, "document.getElementsByTagName('p').length"), "2");
    expectEqual("getElementsByClassName", eval(p, "document.getElementsByClassName('box big').length"), "1");
    expectEqual("wrappers are stable", eval(p, "document.body === document.body && document.querySelector('p') === document.getElementsByTagName('p')[0]"), "true");
    expectEqual("textContent of a subtree", eval(p, "document.querySelector('.intro').textContent"), "'One bold word'");
    expectEqual("nodeType / nodeName", eval(p, "[document.nodeType, document.body.nodeType, document.body.firstChild.nodeName]"), "[ 9, 1, 'DIV' ]");
    expectEqual("text nodes", eval(p, "document.querySelector('.intro').firstChild.nodeValue"), "'One '");
    expectEqual("instanceof", eval(p, "document.body instanceof HTMLElement && document.body instanceof Node"), "true");
    expectEqual("bad selector", eval(p, "try { document.querySelector('##') } catch (e) { e.name }"), "'SyntaxError'");

    // --- Attributes, classList, dataset, style ---
    expectEqual("href is resolved", eval(p, "document.querySelector('a').href"), "'https://test.example/dir/other.html'");
    expectEqual("getAttribute keeps it raw", eval(p, "document.querySelector('a').getAttribute('href')"), "'other.html'");
    expectEqual("dataset", eval(p, "document.querySelector('a').dataset.userId"), "'7'");
    eval(p, "document.querySelector('a').dataset.extraInfo = 'x'");
    expectEqual("dataset write", eval(p, "document.querySelector('a').getAttribute('data-extra-info')"), "'x'");
    eval(p, "const m = document.getElementById('main'); m.classList.add('new'); m.classList.remove('big'); m.classList.toggle('box')");
    expectEqual("classList", eval(p, "document.getElementById('main').className"), "'new'");
    expectEqual("classList.contains", eval(p, "document.getElementById('main').classList.contains('new')"), "true");
    eval(p, "document.querySelector('p').style.backgroundColor = 'red'; document.querySelector('p').style.marginTop = '5px'");
    expectEqual("style writes the attribute", eval(p, "document.querySelector('p').getAttribute('style')"), "'background-color: red; margin-top: 5px;'");
    expectEqual("style reads it back", eval(p, "document.querySelector('p').style.marginTop"), "'5px'");
    eval(p, "document.querySelector('p').setAttribute('title', 'tip')");
    expectEqual("setAttribute", eval(p, "document.querySelector('p').title"), "'tip'");
    expectEqual("hasAttribute / removeAttribute", eval(p, "const q = document.querySelector('p'); q.removeAttribute('title'); q.hasAttribute('title')"), "false");

    // --- Form controls ---
    expectEqual("input value", eval(p, "document.getElementById('field').value"), "'start'");
    eval(p, "document.getElementById('field').value = 'typed by js'");
    expectEqual("value is the control's", eval(p, "document.getElementById('field').value"), "'typed by js'");
    expectEqual("checked", eval(p, "document.getElementById('box').checked"), "true");
    expectEqual("select value", eval(p, "document.getElementById('sel').value + ' ' + document.getElementById('sel').selectedIndex"), "'y 1'");
    eval(p, "document.getElementById('sel').selectedIndex = 0");
    expectEqual("select change", eval(p, "document.getElementById('sel').value"), "'x'");

    // --- Tree changes ---
    eval(p, "const extra = document.createElement('section'); extra.innerHTML = '<h2>Title</h2><p>Body <i>text</i></p>'; document.body.append(extra, 'tail')");
    expectEqual("innerHTML parses", eval(p, "document.querySelector('section h2').textContent + document.querySelector('section i').textContent"), "'Titletext'");
    expectEqual("append with strings", eval(p, "document.body.lastChild.nodeValue"), "'tail'");
    eval(p, "document.querySelector('section').remove()");
    expectEqual("remove", eval(p, "document.querySelector('section')"), "null");
    eval(p, "const b = document.querySelector('b'); b.replaceWith(document.createTextNode('plain'))");
    expectEqual("replaceWith", eval(p, "document.querySelector('.intro').innerHTML"), "'One plain word'");
    eval(p, "document.querySelector('.intro').insertAdjacentHTML('beforeend', '<em>!</em>')");
    expectEqual("insertAdjacentHTML", eval(p, "document.querySelector('.intro em').textContent"), "'!'");
    expectEqual("cloneNode", eval(p, "const c = document.querySelector('.intro').cloneNode(true); [c.isConnected, c.querySelector('em').textContent]"), "[ false, '!' ]");
    expectEqual("cycles are refused", eval(p, "try { const d = document.getElementById('main'); d.querySelector('p').appendChild(d) } catch (e) { 'refused' }"), "'refused'");
    expectEqual("fragments", eval(p, "const f = document.createDocumentFragment(); f.appendChild(document.createElement('hr')); f.appendChild(document.createElement('hr')); document.body.appendChild(f); document.querySelectorAll('hr').length"), "2");
    expectEqual("outerHTML", eval(p, "document.querySelector('hr').outerHTML"), "'<hr>'");
    expect("the page restyles after script changes", p.afterScripts());
    expect("and only when needed", !p.afterScripts());
    bool rendered = false;
    for (const auto& item : p.displayList().items)
        rendered = rendered || item.text.find("plain") != std::string::npos;
    expect("changes are drawn", rendered);

    // --- Layout and computed style ---
    {
        auto lp = pageFrom("<div id=b style='width:200px;height:50px;margin-left:10px;display:flex'></div><span id=s>abc</span>");
        expectEqual("getBoundingClientRect", eval(*lp, "const r = document.getElementById('b').getBoundingClientRect(); [r.left, r.top, r.width, r.height]"),
                    "[ 10, 0, 200, 50 ]");
        expectEqual("offsetWidth", eval(*lp, "document.getElementById('b').offsetWidth"), "200");
        expectEqual("layout follows script changes", eval(*lp, "const el = document.getElementById('b'); el.style.width = '300px'; el.offsetWidth"), "300");
        expectEqual("getComputedStyle", eval(*lp, "getComputedStyle(document.getElementById('b')).display"), "'flex'");
        expectEqual("computed defaults", eval(*lp, "getComputedStyle(document.getElementById('s')).getPropertyValue('display')"), "'inline'");
    }

    // --- window, location, document properties ---
    expectEqual("location", eval(p, "[location.pathname, location.search, location.hash, location.host]"), "[ '/dir/page.html', '?q=1', '#top', 'test.example' ]");
    expectEqual("window aliases", eval(p, "window === globalThis && self === window && document.defaultView === window"), "true");
    expectEqual("document.title", eval(p, "document.title"), "'T'");
    eval(p, "document.title = 'Changed'");
    expectEqual("document.title set", eval(p, "document.title"), "'Changed'");
    expectEqual("innerWidth", eval(p, "innerWidth + 'x' + innerHeight"), "'800x600'");
    expectEqual("navigator", eval(p, "navigator.userAgent.includes('Vireo') && navigator.language"), "'en-US'");
    expectEqual("localStorage", eval(p, "localStorage.setItem('k', 1); [localStorage.getItem('k'), localStorage.length, localStorage.getItem('none')]"), "[ '1', 1, null ]");
    expectEqual("btoa/atob", eval(p, "atob(btoa('hello, world'))"), "'hello, world'");
    expectEqual("matchMedia", eval(p, "[matchMedia('(min-width: 600px)').matches, matchMedia('(max-width: 600px)').matches]"), "[ true, false ]");
    expectEqual("readyState", eval(p, "document.readyState"), "'complete'");
    eval(p, "location.href = 'next.html'");
    auto navigation = p.takeNavigation();
    expect("location.href navigates", navigation && navigation->url.serialize() == "https://test.example/dir/next.html");
    eval(p, "scrollTo(0, 120)");
    auto scroll = p.takeScrollRequest();
    expect("scrollTo asks the window", scroll && *scroll == 120);

    // --- Events and timers ---
    {
        auto ev = pageFrom("<form id=f action='/go'><input id=i name=q></form><button id=b>x</button><p id=log></p><script>"
                           "var fired = 0, loaded = [];"
                           "document.getElementById('b').addEventListener('click', e => { e.target.textContent = 'clicked'; e.preventDefault() });"
                           "document.body.addEventListener('click', e => { document.getElementById('log').textContent = 'bubbled from ' + e.target.id });"
                           "document.getElementById('f').addEventListener('submit', e => e.preventDefault());"
                           "document.getElementById('i').oninput = () => fired += 100;"
                           "setTimeout(() => fired++, 0); setTimeout(() => fired += 10, 50); var tick = setInterval(() => { if (++fired > 1000) clearInterval(tick) }, 3600000);"
                           "addEventListener('DOMContentLoaded', () => loaded.push('dom')); window.onload = () => loaded.push('load');"
                           "</script>");
        expectEqual("DOMContentLoaded and load", eval(*ev, "loaded"), "[ 'dom', 'load' ]");
        expectEqual("zero-delay timers run during load", eval(*ev, "fired"), "1");
        const dom::Element* button = ev->elementById("b");
        expect("a listener can prevent the default", button && !ev->dispatchEvent(button, "click"));
        expectEqual("the listener ran", eval(*ev, "document.getElementById('b').textContent"), "'clicked'");
        expectEqual("events bubble", eval(*ev, "document.getElementById('log').textContent"), "'bubbled from b'");
        expect("timers are pending", ev->nextTimer().has_value());
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        ev->runTimers();
        expectEqual("later timers run when due", eval(*ev, "fired"), "11");
        expect("the interval keeps a timer pending", ev->nextTimer() && *ev->nextTimer() > 1000);
        eval(*ev, "clearInterval(tick)");
        expect("cleared timers are gone", !ev->nextTimer());
        ev->click(1, 1, 0); // focus nothing in particular
        expectEqual("dispatchEvent from scripts", eval(*ev, "let n = 0; const t = new EventTarget(); t.addEventListener('ping', e => n += e.detail); t.dispatchEvent(new CustomEvent('ping', { detail: 5 })); n"), "5");
        expectEqual("once listeners", eval(*ev, "let c = 0; document.body.addEventListener('x', () => c++, { once: true }); document.body.dispatchEvent(new Event('x')); document.body.dispatchEvent(new Event('x')); c"), "1");
    }
    {
        auto nav = pageFrom("<p>redirecting</p><script>location.href = '/elsewhere'</script>");
        auto target = nav->takeNavigation();
        expect("JavaScript redirects are requested", target && target->url.serialize() == "https://test.example/elsewhere");
    }

    // --- fetch and XMLHttpRequest ---
    {
        FetchServer server;
        std::string same = "http://127.0.0.1:" + std::to_string(server.port);
        std::string other = "http://localhost:" + std::to_string(server.port); // another origin
        auto fp = pageAt(same + "/page.html", "<ul id=list></ul><script>"
            "var results = {};"
            "fetch('/data.json').then(r => r.json()).then(d => { results.json = d.items; for (const i of d.items) { const li = document.createElement('li'); li.textContent = i; document.getElementById('list').append(li) } });"
            "fetch('" + other + "/open').then(r => r.text()).then(t => results.open = t);"
            "fetch('" + other + "/closed').then(r => r.text(), e => results.closed = e.name);"
            "fetch('/echo', { method: 'POST', body: 'hello', headers: { 'X-Test': 'yes' } }).then(r => r.text()).then(t => results.post = t);"
            "fetch('" + other + "/echo', { method: 'PUT', body: 'x', headers: { 'X-Test': 'cors' } }).then(r => r.text()).then(t => results.put = t);"
            "fetch('/data.json').then(r => [r.ok, r.status, r.headers.get('Content-Type')]).then(v => results.meta = v);"
            "const xhr = new XMLHttpRequest(); xhr.open('GET', '/data.json'); xhr.responseType = 'json';"
            "xhr.onload = () => results.xhr = [xhr.status, xhr.readyState, xhr.response.items.length]; xhr.send();"
            "fetch('file:///etc/passwd').catch(e => results.file = e.name);"
            "</script>");
        expectEqual("fetch during load: JSON", eval(*fp, "results.json"), "[ 'a', 'b' ]");
        expectEqual("the page shows what it fetched", eval(*fp, "document.querySelectorAll('#list li').length"), "2");
        bool drawn = false;
        for (const auto& item : fp->displayList().items)
            drawn = drawn || item.text == "a";
        expect("and it's rendered", drawn);
        expectEqual("cross-origin with CORS", eval(*fp, "results.open"), "'open data'");
        expectEqual("cross-origin without CORS is refused", eval(*fp, "results.closed"), "'TypeError'");
        expectEqual("POST with a body and a header", eval(*fp, "results.post"), "'POST yes hello'");
        expectEqual("cross-origin PUT after a preflight", eval(*fp, "results.put"), "'PUT cors x'");
        expect("the preflight was sent", server.preflights >= 1);
        expectEqual("Response basics", eval(*fp, "results.meta"), "[ true, 200, 'application/json' ]");
        expectEqual("XMLHttpRequest", eval(*fp, "results.xhr"), "[ 200, 4, 2 ]");
        expectEqual("pages can't read local files", eval(*fp, "results.file"), "'TypeError'");

        // After loading: results arrive through deliverFetches().
        eval(*fp, "results.later = null; fetch('/data.json').then(r => r.json()).then(d => results.later = d.items.length)");
        for (int i = 0; i < 200 && fp->fetchesPending(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            fp->deliverFetches();
        }
        fp->deliverFetches();
        expectEqual("fetch after loading", eval(*fp, "results.later"), "2");
        expectEqual("Headers", eval(*fp, "const h = new Headers({ 'Content-Type': 'a' }); h.append('x', '1'); h.append('X', '2'); [h.get('content-type'), h.get('x')]"), "[ 'a', '1, 2' ]");
        expectEqual("FormData", eval(*fp, "const fd = new FormData(); fd.append('a', 1); fd.append('a', 2); fd.getAll('a')"), "[ '1', '2' ]");
    }

    // --- Module scripts ---
    {
        FetchServer server;
        std::string base = "http://127.0.0.1:" + std::to_string(server.port);
        std::string errors;
        auto mp = pageAt(base + "/page.html",
            "<script type=importmap>{\"imports\": {\"lib\": \"/lib.js\", \"pkg/\": \"/nested/\"}}</script>"
            "<script type=module>"
            "import greet, { answer } from 'lib';"
            "import { doubled } from './nested/a.js';"
            "import { doubled as again } from 'pkg/a.js';"
            "window.mod = [greet('x'), answer, doubled, again, import.meta.url.includes('#module')];"
            "const dynamic = await import('/lib.js');"
            "window.tla = dynamic.answer;"
            "window.order.push('module')"
            "</script>"
            "<script>window.order = ['classic']</script>"
            "<script nomodule>window.legacy = true</script>"
            "<script type=module src=/nested/a.js></script>"
            "<script type=module>import nope from 'not-mapped'; window.bad = true</script>"
            "<script type=module>window.afterBad = true</script>");
        expectEqual("imports: default, named, relative, mapped", eval(*mp, "mod"), "[ 'hi x', 42, 84, 84, true ]");
        expectEqual("top-level await and dynamic import", eval(*mp, "tla"), "42");
        expectEqual("modules run after classic scripts", eval(*mp, "order"), "[ 'classic', 'module' ]");
        expectEqual("nomodule scripts are skipped", eval(*mp, "typeof legacy"), "'undefined'");
        expectEqual("an unresolvable import fails only its module", eval(*mp, "[typeof bad, afterBad]"), "[ 'undefined', true ]");
        expectEqual("modules are strict and scoped", eval(*mp, "typeof greet"), "'undefined'");

        // import() after loading downloads in the background.
        eval(*mp, "window.late = null; import('/nested/a.js').then(m => late = m.doubled)");
        for (int i = 0; i < 400 && mp->fetchesPending(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            mp->deliverFetches();
        }
        mp->deliverFetches();
        expectEqual("import() after loading", eval(*mp, "late"), "84");
        eval(*mp, "window.missing = null; import('not-mapped-either').catch(e => missing = e.name)");
        for (int i = 0; i < 400 && mp->fetchesPending(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            mp->deliverFetches();
        }
        mp->deliverFetches();
        expectEqual("a failed import() rejects", eval(*mp, "missing"), "'TypeError'");
        // A page closed with an import still downloading doesn't hang or leak.
        eval(*mp, "import('/nested/a.js?again')");
    }

    // --- Custom elements are registered ---
    {
        auto cp = pageFrom("<x-card>hello</x-card><script>"
            "var log = [];"
            "customElements.whenDefined('x-card').then(c => log.push('defined ' + (c === XCard)));"
            "class XCard extends HTMLElement {}"
            "Promise.resolve().then(() => { log.push('before'); customElements.define('x-card', XCard) });"
            "</script>");
        expectEqual("whenDefined waits for define", eval(*cp, "log"), "[ 'before', 'defined true' ]");
        expectEqual("get and getName", eval(*cp, "[customElements.get('x-card') === XCard, customElements.getName(XCard), customElements.get('y-card')]"), "[ true, 'x-card', undefined ]");
        expectEqual("bad names", eval(*cp, "try { customElements.define('nodash', class extends HTMLElement {}) } catch (e) { e.name }"), "'SyntaxError'");
        expectEqual("server markup stays", eval(*cp, "document.querySelector('x-card').textContent"), "'hello'");
    }

    // --- localStorage lasts between page loads ---
    {
        std::filesystem::path dir = std::filesystem::temp_directory_path() / ("vireo-storage-" + std::to_string(::getpid()));
        std::filesystem::remove_all(dir);
        Page::setStorageDirectory(dir);
        auto first = pageFrom("<script>localStorage.setItem('theme', 'dark'); localStorage.count = '3'; sessionStorage.setItem('tab', 'x')</script>");
        auto second = pageFrom("<p>again</p>");
        expectEqual("localStorage is still there", eval(*second, "[localStorage.getItem('theme'), localStorage.count, localStorage.length]"), "[ 'dark', '3', 2 ]");
        expectEqual("sessionStorage isn't", eval(*second, "sessionStorage.getItem('tab')"), "null");
        net::Response other;
        other.url = *net::URL::parse("https://other.example/");
        other.status = 200;
        other.headers.add("Content-Type", "text/html");
        other.body = "<p>other site</p>";
        auto otherSite = Page::fromResponse(std::move(other), fonts, { 800, 600 }, Page::Subresources::None);
        expectEqual("other sites don't see it", eval(*otherSite, "localStorage.length"), "0");
        eval(*second, "localStorage.removeItem('theme')");
        auto third = pageFrom("<p>third</p>");
        expectEqual("removals are saved", eval(*third, "[localStorage.getItem('theme'), localStorage.length]"), "[ null, 1 ]");
        expectEqual("quota", eval(*third, "try { localStorage.setItem('big', 'x'.repeat(6 * 1024 * 1024)) } catch (e) { e.name }"), "'QuotaExceededError'");
        Page::setStorageDirectory({});
        std::filesystem::remove_all(dir);
    }

    // --- Errors don't stop the page ---
    {
        auto ep = pageFrom("<p id=x>before</p><script>undefinedFunction()</script><script>document.getElementById('x').textContent = 'after'</script>");
        expectEqual("a failing script doesn't stop the next", eval(*ep, "document.getElementById('x').textContent"), "'after'");
    }
    {
        auto lp = pageFrom("<div id=t></div><script>const s = document.createElement('script'); s.textContent = \"document.getElementById('t').textContent = 'loaded'\"; document.head.appendChild(s)</script>");
        expectEqual("scripts added by scripts run", eval(*lp, "document.getElementById('t').textContent"), "'loaded'");
    }
    {
        auto lazy = pageFrom("<img id=i data-src='real.png'><script>new IntersectionObserver(es => es.forEach(e => { if (e.isIntersecting) e.target.src = e.target.dataset.src })).observe(document.getElementById('i'))</script>");
        expectEqual("IntersectionObserver lazy loading", eval(*lazy, "document.getElementById('i').getAttribute('src')"), "'real.png'");
    }
    {
        Page::setScriptingEnabled(false);
        auto off = pageFrom("<p id=x>static</p><script>document.getElementById('x').textContent = 'js'</script>");
        expect("scripting can be turned off", !off->hasScripting());
        Page::setScriptingEnabled(true);
    }

    return test::summary("script");
}
