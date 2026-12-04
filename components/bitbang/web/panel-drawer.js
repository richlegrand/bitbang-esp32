/*
 * A panel as a drawer: closed until asked for, then over the page from the
 * left, without moving it.
 *
 * Why not the fold (panel-fold.js), which the settings panel had first as a
 * column beside the page. The column was open by default, so a first visit
 * gave 300px of the page to something visited rarely; folded, it left a
 * strip the page had to lay itself out around, in CSS each page wrote for
 * itself; and the toggle lived inside the panel, so a page could not put it
 * by its own title. Opening or folding also resized what the page is for --
 * the video, a scope that had measured its columns.
 *
 * A drawer moves nothing. It sits over the page's left edge, 320px, and the
 * page goes on under and beside it: not modal, nothing dimmed, Esc, the
 * button or a press outside it closes it. The button is the page's, anywhere:
 *
 *     <button data-bitbang-open="settings"></button>
 *
 * which, left empty, gets the gear; a page that has none gets one, a gear in
 * the top left corner. The pin,
 * left of Close, docks the drawer, for a page worth watching while adjusting it (the camera's
 * exposure): the page's body moves over by the drawer's width and the drawer
 * stays open, remembered per page by the browser. On a phone it is the full
 * width and does not pin.
 *
 * From the bottom too, for the console (edge 'bottom'): 18rem tall, the
 * height the console had as a row along the page, opened by a terminal icon;
 * pinned, it takes the bottom of the page instead of covering it.
 *
 * The state is attributes on the host, so a page can style around it:
 * data-bb-drawer="left" or "bottom", data-bb-open while open, data-bb-pinned
 * while pinned, and data-bb-docked-left or data-bb-docked-bottom on <html>
 * while a pinned drawer takes that edge of the page.
 */

/* Inside the panel's shadow root: the host's place and look, and the two
   buttons, whose look is the fold's toggle's (FOLD_CSS) so a page with both
   kinds of panel shows one kind of button. */
export const DRAWER_CSS = `
  /* bottom: above a drawer pinned along the bottom (--bb-dock-bottom, set on
     <html> while one is), so a pinned console and the settings share the
     window rather than one covering the other. */
  :host([data-bb-drawer]) {
    position: fixed; top: 0; bottom: var(--bb-dock-bottom, 0); left: 0; z-index: 1000;
    box-sizing: border-box; width: min(320px, 100vw); max-width: none;
    padding: .9rem 1rem; overflow-y: auto; overscroll-behavior: contain;
    background: var(--bg, Canvas);
    border-right: 1px solid var(--line);
    box-shadow: 0 0 24px #0009;
    transform: translateX(-100%); visibility: hidden;
    transition: transform .22s ease, visibility 0s linear .22s;
  }
  :host([data-bb-drawer][data-bb-open]) {
    transform: none; visibility: visible; transition: transform .22s ease;
  }
  :host([data-bb-drawer][data-bb-pinned]) { box-shadow: none; }
  /* From the bottom: the page's width, 18rem tall. */
  :host([data-bb-drawer="bottom"]) {
    top: auto; bottom: 0; right: 0; width: auto; height: 18rem;
    padding: .6rem 1rem .4rem;
    border-right: 0; border-top: 1px solid var(--line);
    transform: translateY(100%);
  }
  /* A phone: the whole width, as a sheet; from the bottom, the whole height. */
  @media (max-width: 639px) {
    :host([data-bb-drawer]) { width: 100vw; border-right: 0; }
    :host([data-bb-drawer="bottom"]) { height: 100vh; height: 100dvh; }
  }
  @media (prefers-reduced-motion: reduce) {
    :host([data-bb-drawer]), :host([data-bb-drawer][data-bb-open]) { transition: none; }
  }
  #drawer-btns { display: flex; gap: .5rem; margin-right: auto; }
  #close, #pin {
    font: 11px/1.3 -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto,
          "Helvetica Neue", Arial, sans-serif;
    width: 5.5em; padding: .35rem 0; text-align: center;
    color: inherit; background: none; cursor: pointer;
    border: 1px solid var(--line); border-radius: 5px;
  }
  /* The pin is an icon, square, as tall as Close beside it. */
  #pin { width: auto; padding: 0 .45rem; display: inline-flex; align-items: center; }
  #close:hover, #pin:hover { border-color: var(--accent); }
  #close:focus-visible, #pin:focus-visible { outline: 2px solid var(--accent); outline-offset: 1px; }
  #pin[aria-pressed="true"] { border-color: var(--accent); color: var(--accent); }
  @media (max-width: 639px) { #pin { display: none; } }
`;

/* The buttons, for the panel's top row. */
export const DRAWER_BUTTONS = `<span id="drawer-btns">
  <button class="action" id="pin" aria-pressed="false" aria-label="Pin beside the page"
          title="Pin beside the page"><svg viewBox="0 0 24 24" width="16" height="16"
    aria-hidden="true" fill="none" stroke="currentColor" stroke-width="2"
    stroke-linecap="round" stroke-linejoin="round"><path d="M12 17v5"/><path
    d="M9 10.76a2 2 0 0 1-1.11 1.79l-1.78.9A2 2 0 0 0 5 15.24V16a1 1 0 0 0 1 1h12a1
    1 0 0 0 1-1v-.76a2 2 0 0 0-1.11-1.79l-1.78-.9A2 2 0 0 1 15 10.76V7a1 1 0 0 1
    1-1 2 2 0 0 0 0-4H8a2 2 0 0 0 0 4 1 1 0 0 1 1 1z"/></svg></button>
  <button class="action" id="close">Close</button></span>`;

/* Outside the shadow root, once a page: the page moving over for a pinned
   drawer, and the corner button a page gets when it placed none. */
const PAGE_CSS = `
  @media (min-width: 640px) {
    html[data-bb-docked-left] body { margin-left: 320px; }
    html[data-bb-docked-bottom] body { padding-bottom: 18rem; }
  }
  .bb-open-corner { position: fixed; top: .5rem; left: .5rem; z-index: 999;
    display: inline-flex; padding: .3rem; border-radius: 6px; cursor: pointer;
    color: #888; background: none; border: 1px solid #8886; }
  .bb-open-corner.bb-bottom { top: auto; left: auto; bottom: .5rem; right: .5rem; }
  .bb-open-corner:hover, .bb-open-corner[aria-expanded="true"] { color: #3b82f6; }
`;

/* A terminal: a filled rectangle with the prompt, >_, cut out of it, so it
   reads at a glance beside the gear. In the button's own color. */
export const TERMINAL_SVG = `<svg viewBox="0 0 24 24" width="20" height="20" aria-hidden="true"
  fill="currentColor" fill-rule="evenodd"><path d="M4 4h16a2 2 0 0 1 2 2v12a2 2 0 0 1-2
  2H4a2 2 0 0 1-2-2V6a2 2 0 0 1 2-2zM5.8 8.4L7.2 7l5 5-5 5-1.4-1.4L9.4 12zM13
  15h5v2h-5z"/></svg>`;

/* A gear: what a settings button is, wherever it is. Strokes in the
   button's own color. Exported for a page's own button to use the same. */
export const GEAR_SVG = `<svg viewBox="0 0 24 24" width="20" height="20" aria-hidden="true"
  fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round"
  stroke-linejoin="round"><circle cx="12" cy="12" r="3"/><path d="M19.4 15a1.65
  1.65 0 0 0 .33 1.82l.06.06a2 2 0 1 1-2.83 2.83l-.06-.06a1.65 1.65 0 0
  0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 1 1-4 0v-.09a1.65 1.65 0 0
  0-1.08-1.51 1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 1 1-2.83-2.83l.06-.06a1.65
  1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 1 1 0-4h.09a1.65 1.65 0 0 0
  1.51-1.08 1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 1 1 2.83-2.83l.06.06a1.65
  1.65 0 0 0 1.82.33H9a1.65 1.65 0 0 0 1-1.51V3a2 2 0 1 1 4 0v.09a1.65 1.65 0 0 0
  1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 1 1 2.83 2.83l-.06.06a1.65 1.65 0
  0 0-.33 1.82V9a1.65 1.65 0 0 0 1.51 1H21a2 2 0 1 1 0 4h-.09a1.65 1.65 0 0
  0-1.51 1z"/></svg>`;

function pageStyle() {
  if (document.getElementById('bb-drawer-css')) return;
  const s = document.createElement('style');
  s.id = 'bb-drawer-css';
  s.textContent = PAGE_CSS;
  document.head.appendChild(s);
}

/*
 * host     the element the panel is mounted on, which becomes the drawer
 * root     its shadow root, holding #close and #pin (DRAWER_BUTTONS)
 * name     what it is: "settings" -- the value of data-bitbang-open that
 *          opens it, and part of the key pinning is remembered under
 * label    the opening button's name (an icon, so its tooltip and what a
 *          screen reader says)
 * edge     'left' (the default) or 'bottom'
 * icon     the opening button's icon: GEAR_SVG (the default), TERMINAL_SVG
 * onChange called with true when it opens and false when it closes
 *
 * Returns { isOpen }.
 */
export function drawer({ host, root, name, label, edge = 'left', icon = GEAR_SVG, onChange }) {
  pageStyle();
  host.setAttribute('data-bb-drawer', edge);
  /* Focusable, so Esc reaches it from inside, and so opening can move the
     focus there for a keyboard. */
  host.tabIndex = -1;

  const KEY = 'bb-' + name + '-pinned:' + location.pathname;
  const close = root.getElementById('close');
  const pin = root.getElementById('pin');
  const sel = `[data-bitbang-open="${name}"]`;
  /* The icon, its tooltip and its name, on a button that has none of its
     own: the page writes <button data-bitbang-open="settings"></button>
     where it wants it and styles it, and the icon is the same everywhere. */
  const dress = (b) => {
    b.innerHTML = icon;
    if (!b.hasAttribute('aria-label')) b.setAttribute('aria-label', label);
    if (!b.title) b.title = label;
  };
  const placed = document.querySelectorAll(sel);
  for (const b of placed) {
    if (!b.firstElementChild && !b.textContent.trim()) dress(b);
  }
  if (!placed.length) {
    const b = document.createElement('button');
    b.className = 'bb-open-corner' + (edge === 'bottom' ? ' bb-bottom' : '');
    b.setAttribute('data-bitbang-open', name);
    dress(b);
    document.body.appendChild(b);
  }

  let open = false, pinned = false;
  const set = (o, p, quiet) => {
    const was = open, wasPinned = pinned;
    open = o;
    pinned = o && p;
    host.toggleAttribute('data-bb-open', open);
    host.toggleAttribute('data-bb-pinned', pinned);
    document.documentElement.toggleAttribute('data-bb-docked-' + edge, pinned);
    if (edge === 'bottom') {
      document.documentElement.style.setProperty('--bb-dock-bottom', pinned ? '18rem' : '0px');
    }
    pin.setAttribute('aria-pressed', String(pinned));
    const what = pinned ? 'Unpin: back over the page'
               : edge === 'bottom' ? 'Pin below the page' : 'Pin beside the page';
    pin.title = what;
    pin.setAttribute('aria-label', what);
    for (const b of document.querySelectorAll(sel)) b.setAttribute('aria-expanded', String(open));
    try { localStorage.setItem(KEY, pinned ? '1' : '0'); } catch (e) { /* fine */ }
    /* The page's layout moved if the dock did: let anything that measured
       itself know, as a window resize would. Open or closed over the page,
       nothing moved. */
    if (pinned !== wasPinned) dispatchEvent(new Event('resize'));
    if (open !== was && !quiet) onChange?.(open);
  };

  /* Pinned last time: open and pinned now. Otherwise closed. Not a change
     anyone made, so onChange isn't told: the panel is still being built, and
     loads its values anyway. */
  let kept = false;
  try { kept = localStorage.getItem(KEY) === '1'; } catch (e) { /* fine */ }
  set(kept, kept, true);

  /* Any opener, the page's or the corner's, wherever and whenever it was
     added: one listener on the document. */
  document.addEventListener('click', (e) => {
    const b = e.target.closest?.(sel);
    if (!b) return;
    if (open) {
      set(false, false);
    } else {
      set(true, false);
      host.focus({ preventScroll: true });
    }
  });
  close.onclick = () => set(false, false);
  pin.onclick = () => set(true, !pinned);
  addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && open && !pinned) set(false, false);
  });
  /* A press anywhere else closes it too, unless pinned: pinned is the drawer
     saying it wants to stay while the page is used. On pointerdown, so a
     slider dragged out past the edge and let go there doesn't count, and in
     the capture phase, so a page that stops its own clicks can't keep it
     open. composedPath, because the press may be deep in the shadow root (an
     ask()'s Yes). An opener is left to the click above, or this would close
     it and that would open it again. */
  addEventListener('pointerdown', (e) => {
    if (!open || pinned) return;
    const path = e.composedPath();
    if (path.includes(host)) return;
    if (path.some(el => el instanceof Element && el.matches(sel))) return;
    set(false, false);
  }, true);

  return { isOpen: () => open };
}
