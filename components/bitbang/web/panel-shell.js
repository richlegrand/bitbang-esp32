/*
 * What every panel starts with: a shadow root on the host with the shared
 * styles in it, and a mount when the page is ready.
 *
 * In the core rather than either component: the console's panel and the
 * settings panel both import it, by relative path from /__bitbang__/.
 */

import { THEME_CSS, CONTROL_CSS } from './setting-control.js';
import { FOLD_CSS } from './panel-fold.js';
import { DRAWER_CSS } from './panel-drawer.js';

/*
 * Attach the shadow root and fill it.
 *
 *   title      false when embedded: the host gets data-bb-embedded, so the
 *              panel's stylesheet can drop the page padding and reading-width
 *              cap, since the sketch chose the column
 *   css        the panel's own rules
 *   drawer     true for a drawer, which adds DRAWER_CSS and then drawerCss
 *   html       the panel's markup, appended after the style
 *
 * The shared pieces go first, so the panel's own rules can refine them; the
 * drawer's last, as it places the host over the embedded rules.
 */
export function panelShell(host, { title, css, drawer = false, drawerCss = '', html = '' }) {
  if (!title) host.setAttribute('data-bb-embedded', '');
  const root = host.attachShadow({ mode: 'open' });
  const style = document.createElement('style');
  style.textContent = THEME_CSS + CONTROL_CSS + css + FOLD_CSS
                    + (drawer ? DRAWER_CSS + drawerCss : '');
  root.appendChild(style);
  const frag = document.createElement('div');
  frag.innerHTML = html;
  while (frag.firstChild) root.appendChild(frag.firstChild);
  return root;
}

/* Run `mountDeclared` once the document is parsed. A module script is
   deferred, so it normally is by the time this runs; the check is for a page
   that imports a panel dynamically and early. */
export function autoMount(mountDeclared) {
  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', mountDeclared);
  } else {
    mountDeclared();
  }
}
