/*
 * The one line a device page includes.
 *
 *     <canvas data-bitbang-stream="cam"></canvas>
 *     <div data-bitbang-page="settings"></div>
 *     <script src="/__bitbang__/bitbang.js"></script>
 *
 * It loads what the page actually asked for and nothing else.
 *
 * The name is the contract. Everything behind it -- which files exist, what they
 * are called, how they split, whether a renderer is one module or three -- is
 * the server's to change, and a device flashed today keeps working through all
 * of it. That is the whole reason for the indirection, and it is worth one extra
 * request: firmware is the one part of this system that cannot be fixed by a
 * deploy, so it should contain as little as possible, and an asset filename is
 * the kind of thing that gets renamed.
 *
 * This is what the service worker used to do by prepending script tags to every
 * device HTML response. Same job, from inside the page, at the page's request,
 * and only for what the page has elements for. What injection bought was that
 * firmware needed no include line at all; what it cost was 15 KB on pages with
 * no stream element, a page that works because of something absent from its
 * source, and two different stories for how a library arrives. The two real
 * shims are still injected -- xhr-shim and ws-shim replace window.fetch and
 * window.WebSocket and have to be in place before the page's first line.
 *
 * The migration: firmware with the attributes and no script tag rendered before
 * and does not now. That is one reflash, and the last time it will be needed for
 * a change on this side.
 */
(function () {
    'use strict';

    /* Loaded twice does nothing the second time, so a page that includes it and
       is also served an old injected prefix is safe either way round. */
    if (window.__bitbangLoader) {
        return;
    }
    window.__bitbangLoader = true;

    const ASSETS = '/__bitbang__/';

    /* A script element rather than import(), because what it loads is not all
       modules: stream-shim.js is a classic script that publishes window.BitBang,
       settings-panel.js is a module with an export. Appending an element handles
       both and is what the service worker was doing anyway. */
    function load(name, module) {
        return new Promise((resolve, reject) => {
            const s = document.createElement('script');
            if (module) s.type = 'module';
            s.src = ASSETS + name;
            s.onload = resolve;
            s.onerror = () => reject(new Error(name + ' did not load'));
            document.head.appendChild(s);
        });
    }

    /* element -> what renders it. The only table in here, and the only thing
       that changes when a new kind of element is added.

       By selector rather than attribute, because data-bitbang-page names which
       panel: "settings" and "console" are different files, and a page with
       only a console should not fetch the settings panel to find that out.

       `module` is the file's own business rather than the page's: a page says
       what it wants rendered and this knows how the thing that renders it is
       built. */
    const WANTS = [
        { sel: '[data-bitbang-stream]',          file: 'stream-shim.js',    module: false },
        { sel: '[data-bitbang-page="settings"]', file: 'settings-panel.js', module: true  },
        { sel: '[data-bitbang-page="console"]',  file: 'console-panel.js',  module: true  },
    ];

    function boot() {
        for (const w of WANTS) {
            /* The scan has to happen regardless -- whatever loads has to find
               these elements -- so asking first costs a selector match and saves
               the whole fetch on a page that has none. A device serving plain
               pages was pulling 15 KB of stream machinery it had no element
               for. */
            if (!document.querySelector(w.sel)) {
                continue;
            }
            load(w.file, w.module).catch(err => {
                /* Named, because the failure is otherwise silent: elements never
                   bind and nothing appears anywhere a person is looking. That is
                   the one failure mode injection did not have. */
                console.error('[bitbang] ' + w.sel + ': ' + err.message);
            });
        }

        /* A panel nobody renders would otherwise be an empty div with no
           explanation anywhere. */
        for (const el of document.querySelectorAll('[data-bitbang-page]')) {
            if (!WANTS.some(w => el.matches(w.sel))) {
                console.error('[bitbang] no panel called "' +
                              el.getAttribute('data-bitbang-page') + '"');
            }
        }
    }

    /*
     * BitBang.ask(question, opts): a yes-or-no question over the page, for a
     * page's own "are you sure?". Resolves true for yes, false for no or Esc.
     *
     *     if (await BitBang.ask('Erase every recording?',
     *                           { yes: 'Erase', danger: true })) { ... }
     *
     * Not the browser's confirm(), which a page served through BitBang must
     * not use (nor alert() or prompt()): the browser titles those with the
     * page's origin, and a device page's origin is the device's own label at
     * bitba.ng -- "2ofot6uywg6xgoeo.bitba.ng says". They also stop the page's
     * scripts while open, so a stream or a scope freezes behind them, and a
     * browser can offer to suppress them, after which confirm() is false
     * without asking. This is an HTML <dialog>: modal, focus kept inside it,
     * Esc to cancel, and the page goes on running underneath.
     *
     *   opts.yes     the yes button's words (default "Yes"): better a verb
     *   opts.no      the no button's (default "Cancel")
     *   opts.danger  the yes button in red, and the focus on no, so Enter
     *                pressed without reading does nothing it can't take back
     *
     * Colors follow the page's color-scheme (Canvas, CanvasText); a page sets
     * --bb-accent for the yes button's.
     */
    const ASK_CSS = `
      dialog.bb-ask { box-sizing: border-box; max-width: min(26rem, calc(100vw - 2rem));
        padding: 1.1rem 1.2rem; border: 1px solid #8886; border-radius: 10px;
        background: Canvas; color: CanvasText; box-shadow: 0 10px 40px #0008;
        font: 15px/1.45 -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto,
              "Helvetica Neue", Arial, sans-serif; }
      dialog.bb-ask::backdrop { background: #0007; }
      dialog.bb-ask p { margin: 0 0 1rem; white-space: pre-line; }
      dialog.bb-ask .bb-ask-btns { display: flex; justify-content: flex-end; gap: .5rem;
        flex-wrap: wrap; }
      dialog.bb-ask button { font: inherit; padding: .4rem 1rem; border-radius: 6px;
        cursor: pointer; border: 1px solid #8888; background: none; color: inherit; }
      dialog.bb-ask button:focus-visible { outline: 2px solid var(--bb-accent, #3b82f6);
        outline-offset: 2px; }
      dialog.bb-ask .bb-ask-yes { color: #fff; background: var(--bb-accent, #3b82f6);
        border-color: var(--bb-accent, #3b82f6); }
      dialog.bb-ask .bb-ask-yes.bb-danger { background: #c4302b; border-color: #c4302b; }
    `;

    function ask(question, opts) {
        opts = opts || {};
        /* A browser without <dialog> -- none current -- gets the old way. */
        if (typeof HTMLDialogElement !== 'function') {
            return Promise.resolve(window.confirm(question));
        }
        if (!document.getElementById('bb-ask-css')) {
            const st = document.createElement('style');
            st.id = 'bb-ask-css';
            st.textContent = ASK_CSS;
            document.head.appendChild(st);
        }
        return new Promise((resolve) => {
            const d = document.createElement('dialog');
            d.className = 'bb-ask';
            const p = document.createElement('p');
            p.textContent = String(question);
            const btns = document.createElement('div');
            btns.className = 'bb-ask-btns';
            const no = document.createElement('button');
            no.type = 'button';
            no.textContent = opts.no || 'Cancel';
            const yes = document.createElement('button');
            yes.type = 'button';
            yes.className = 'bb-ask-yes' + (opts.danger ? ' bb-danger' : '');
            yes.textContent = opts.yes || 'Yes';
            btns.append(no, yes);
            d.append(p, btns);
            d.setAttribute('aria-label', String(question));
            let answer = false;
            yes.onclick = () => { answer = true; d.close(); };
            no.onclick = () => d.close();
            /* Esc closes it too, as no. */
            d.addEventListener('close', () => { d.remove(); resolve(answer); });
            document.body.appendChild(d);
            d.showModal();
            (opts.danger ? no : yes).focus();
        });
    }

    window.BitBang = window.BitBang || {};
    window.BitBang.ask = ask;

    /* A classic script in the head runs while the document is still parsing, so
       the elements it is looking for may not exist yet. */
    if (document.readyState === 'loading') {
        document.addEventListener('DOMContentLoaded', boot);
    } else {
        boot();
    }
})();
