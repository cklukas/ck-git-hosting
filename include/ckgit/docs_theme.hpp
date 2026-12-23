// Copyright (c) 2026 C. Klukas. All rights reserved.
// SPDX-License-Identifier: MIT

#pragma once

#include <string_view>

namespace ckgit {

// The stylesheet every ckdocs page embeds: the dashboard's colour tokens and
// typography (copied, so the tool never depends on web/style.hpp), a
// header / sidebar + main / footer grid, tabs, native <details> groups, the
// "On this page" outline, alerts, task lists, syntax highlighting, a
// portal's <details> site selector and welcome-page cards, the language
// menu, the home layout's hero and feature cards, tag lists, and a sidebar
// that collapses behind a checkbox toggle under 700px. No script. The rules
// for what Markdown itself renders (code groups, footnotes, math, ...) are
// kMarkdownStyles, which every page embeds after these.
inline constexpr std::string_view kDocsStyles = R"CSS(
:root{color-scheme:light dark;--bg:#fafbfd;--panel:#fff;--text:#18212b;--muted:#59636d;--line:#d9e0e7;--accent:#145ea8;--tint:#edf4fb}
@media(prefers-color-scheme:dark){:root{--bg:#131920;--panel:#1b242e;--text:#dce5ed;--muted:#a5b1be;--line:#344251;--accent:#7db8ee;--tint:#263e53}}
*{box-sizing:border-box}
body{margin:0;font:15px/1.6 system-ui,sans-serif;background:var(--bg);color:var(--text);min-height:100vh;display:flex;flex-direction:column}
a{color:var(--accent);text-decoration:none}a:hover{text-decoration:underline}
a:focus-visible,summary:focus-visible,input:focus-visible{outline:3px solid var(--accent);outline-offset:3px}
.skip-link{position:absolute;left:1rem;top:-5rem;background:var(--panel);padding:.6rem;z-index:2}.skip-link:focus{top:.5rem}
header.site{position:relative;display:flex;align-items:center;gap:1rem;flex-wrap:wrap;padding:.9rem 2rem;border-bottom:1px solid var(--line);background:var(--panel)}
.brand{display:inline-flex;align-items:center;gap:.6rem;font-weight:700;font-size:1.15rem;color:var(--text);letter-spacing:-.02em}.brand:hover{text-decoration:none}.brand img{height:1.8rem;width:auto}
.site-select{position:relative;font-size:.92rem}.site-select>summary{display:inline-flex;align-items:center;gap:.4rem;padding:.25rem .75rem;border:1px solid var(--line);border-radius:1rem;background:var(--panel);color:var(--text);cursor:pointer;list-style:none;white-space:nowrap}
.site-select>summary::-webkit-details-marker{display:none}.site-select>summary:after{content:"▾";color:var(--muted);font-size:.8em}.site-select[open]>summary:after{content:"▴"}.site-select>summary:hover{background:var(--tint)}
.site-select ul{position:absolute;left:0;top:calc(100% + .35rem);z-index:6;min-width:100%;width:max-content;max-width:min(22rem,90vw);margin:0;padding:.3rem;list-style:none;background:var(--panel);border:1px solid var(--line);border-radius:.6rem;box-shadow:0 .6rem 1.8rem #0003}
.site-select li a{display:flex;align-items:center;gap:.5rem;padding:.4rem .7rem;border-radius:.4rem;color:var(--text)}.site-select li a:hover,.site-select li a:focus-visible{background:var(--tint);text-decoration:none}.site-select li a[aria-current=true]{color:var(--accent);font-weight:600}.site-select-icon{display:block;flex:0 0 var(--site-select-icon-size);width:var(--site-select-icon-size);height:var(--site-select-icon-size);object-fit:contain;object-position:center}.site-select-separator{height:1px;margin:.3rem .7rem;background:var(--line)}
nav.tabs{display:flex;gap:.8rem;flex-wrap:wrap;align-items:center}.tab-link,.tab-menu>summary{padding:.4rem .15rem;color:var(--text);border-bottom:2px solid transparent}.tab-link[aria-current=page],.tab-link.is-active,.tab-menu.is-active>summary{font-weight:600;color:var(--accent);border-bottom-color:var(--accent)}
nav.links{margin-left:auto;display:flex;gap:1rem;flex-wrap:wrap;font-size:.92rem}.search~nav.links{margin-left:0}
.page{display:grid;grid-template-columns:minmax(230px,17rem) minmax(0,1fr);gap:2.5rem;max-width:1440px;width:100%;margin:0 auto;padding:1.5rem 2rem;flex:1}
aside.sidebar{font-size:.92rem;align-self:start;position:sticky;top:1rem;max-height:calc(100vh - 2rem);overflow:auto}
.side-title{font-size:.78rem;text-transform:uppercase;letter-spacing:.06em;color:var(--muted);margin:1.4rem 0 .4rem;font-weight:600}aside .side-title:first-child{margin-top:0}
aside ul{list-style:none;margin:0;padding:0}aside li{margin:0}aside li ul{padding-left:.8rem;margin:0}
aside a{display:block;padding:.28rem .55rem;border-radius:.3rem;color:var(--text)}aside a:hover{background:var(--tint);text-decoration:none}aside a[aria-current=page]{background:var(--tint);color:var(--accent);font-weight:600}
.nav-group{margin:.4rem 0;padding:0;border:0;background:none}.nav-group>ul{margin:0;padding-left:.8rem}.nav-group>summary{display:flex;align-items:center;justify-content:space-between;gap:.75rem;padding:.35rem .55rem;border-radius:.35rem;cursor:pointer;font-weight:600;list-style:none;color:var(--text)}.nav-group>summary::-webkit-details-marker{display:none}.nav-group>summary:hover{background:var(--tint)}.nav-group[open]>summary{margin:0 0 .15rem}.nav-chevron{display:block;width:14px;height:14px;flex-shrink:0;fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round;stroke-linejoin:round;color:var(--muted)}.nav-group[open]>summary .nav-chevron{transform:rotate(90deg)}
.nav-switch,.nav-toggle{display:none}
main{min-width:0}
nav.crumbs ol{list-style:none;display:flex;flex-wrap:wrap;gap:.4rem;margin:0 0 1rem;padding:0;font-size:.9rem;color:var(--muted)}nav.crumbs li+li:before{content:"›";margin-right:.4rem}
article{overflow-wrap:anywhere}article>:first-child{margin-top:0}
h1{font-size:2rem;letter-spacing:-.03em;line-height:1.2;margin:.2rem 0 1rem}h2{font-size:1.4rem;margin-top:2.2rem;padding-top:.7rem;border-top:1px solid var(--line)}h3{font-size:1.1rem;margin-top:1.6rem}
.byline{margin:0 0 1.25rem;color:var(--muted);font-size:.9rem}h1+.byline{margin-top:-.5rem}
h1,h2,h3,h4,h5,h6{scroll-margin-top:1rem}article :target{background:var(--tint)}
code,pre{font-family:ui-monospace,SFMono-Regular,Consolas,monospace;font-size:.88em}
pre{overflow:auto;white-space:pre;tab-size:4;background:var(--panel);border:1px solid var(--line);border-radius:.4rem;padding:1rem}
code{background:var(--tint);padding:.1rem .3rem;border-radius:.25rem}pre code{background:none;padding:0}
blockquote{border-left:3px solid var(--line);margin:1rem 0;padding-left:1rem;color:var(--muted)}
kbd{font:.85em ui-monospace,SFMono-Regular,Consolas,monospace;padding:.1em .4em;border:1px solid var(--line);border-bottom-width:2px;border-radius:.3em;background:var(--tint)}
article details{margin:1rem 0;padding:.5rem 1rem;border:1px solid var(--line);border-radius:.4rem}article details>summary{cursor:pointer;font-weight:600}article details[open]>summary{margin-bottom:.5rem}
img{max-width:100%}img:not([height]){height:auto}
figure.mermaid{margin:1.5rem 0;padding:1rem;overflow:auto;border:1px solid var(--line);border-radius:.6rem}
figure.mermaid img{display:block;margin:auto}
.table-wrap,article table{display:block;overflow:auto;max-width:100%}article table{border-collapse:collapse}th,td{text-align:left;padding:.5rem .7rem;border:1px solid var(--line);vertical-align:top}th{background:var(--tint)}
/* article's own overflow-wrap:anywhere (below) exists for long unbroken
   strings such as URLs and paths; inside a table cell it instead fractures
   ordinary short code words like "version" once a narrow column squeezes
   them, so cells opt back out -- the table already scrolls horizontally. */
article th,article td{overflow-wrap:normal;word-break:normal}
hr{border:0;border-top:1px solid var(--line);margin:2rem 0}
.alert{--alert:var(--accent);margin:1rem 0;padding:.7rem 1rem;border-left:4px solid var(--alert);border-radius:.25rem;background:var(--tint)}.alert>:last-child{margin-bottom:0}.alert-title{margin:0 0 .35rem;font-weight:600;color:var(--alert)}
.alert-note{--alert:#0969da}.alert-tip{--alert:#1a7f37}.alert-important{--alert:#8250df}.alert-warning{--alert:#9a6700}.alert-caution{--alert:#cf222e}
.contains-task-list{list-style:none;padding-left:.4rem}.task-list-item input{margin:0 .45rem 0 0;vertical-align:-.1rem}
.hl-c{color:#59636e;font-style:italic}.hl-s{color:#0a3069}.hl-k{color:#cf222e}.hl-n{color:#0550ae}.hl-a{color:#116329}.hl-p{color:#8250df}.hl-v{color:#953800}
@media(prefers-color-scheme:dark){html:not([data-theme=light]) .alert-note{--alert:#4493f8}html:not([data-theme=light]) .alert-tip{--alert:#3fb950}html:not([data-theme=light]) .alert-important{--alert:#ab7df8}html:not([data-theme=light]) .alert-warning{--alert:#d29922}html:not([data-theme=light]) .alert-caution{--alert:#f85149}html:not([data-theme=light]) .hl-c{color:#9198a1}html:not([data-theme=light]) .hl-s{color:#a5d6ff}html:not([data-theme=light]) .hl-k{color:#ff7b72}html:not([data-theme=light]) .hl-n{color:#79c0ff}html:not([data-theme=light]) .hl-a{color:#7ee787}html:not([data-theme=light]) .hl-p{color:#d2a8ff}html:not([data-theme=light]) .hl-v{color:#ffa657}}
)CSS" R"CSS(:root[data-theme=dark] .alert-note{--alert:#4493f8}:root[data-theme=dark] .alert-tip{--alert:#3fb950}:root[data-theme=dark] .alert-important{--alert:#ab7df8}:root[data-theme=dark] .alert-warning{--alert:#d29922}:root[data-theme=dark] .alert-caution{--alert:#f85149}:root[data-theme=dark] .hl-c{color:#9198a1}:root[data-theme=dark] .hl-s{color:#a5d6ff}:root[data-theme=dark] .hl-k{color:#ff7b72}:root[data-theme=dark] .hl-n{color:#79c0ff}:root[data-theme=dark] .hl-a{color:#7ee787}:root[data-theme=dark] .hl-p{color:#d2a8ff}:root[data-theme=dark] .hl-v{color:#ffa657}
nav.pager{display:flex;justify-content:space-between;gap:1rem;margin:2.5rem 0 0;padding-top:1rem;border-top:1px solid var(--line);font-size:.95rem}nav.pager a{max-width:48%}nav.pager .next{margin-left:auto;text-align:right}nav.pager small{display:block;color:var(--muted);font-size:.8rem}
.search{position:relative;margin-left:auto;display:flex;align-items:center;gap:.5rem}.search [hidden]{display:none!important}.search input{font:inherit;padding:.35rem .8rem;border:1px solid var(--line);border-radius:1rem;background:var(--panel);color:var(--text);width:11rem;max-width:40vw}.search input:focus-visible{outline:3px solid var(--accent);outline-offset:2px}
.search-results{position:absolute;right:0;top:calc(100% + .4rem);width:22rem;max-width:85vw;max-height:70vh;overflow:auto;background:var(--panel);border:1px solid var(--line);border-radius:.6rem;box-shadow:0 .6rem 1.8rem #0003;padding:.35rem;z-index:5;text-align:left}
.search-result{display:block;padding:.5rem .6rem;border-radius:.4rem;color:var(--text)}.search-result:hover,.search-result:focus-visible{background:var(--tint);text-decoration:none}.search-result b{color:var(--accent)}.search-result span{display:block;margin-top:.15rem;font-size:.85rem;color:var(--muted);font-weight:400}.search-status{margin:0;padding:.55rem .65rem;font-size:.88rem;color:var(--muted)}
@media(max-width:700px){.search input{width:9rem;max-width:60vw}.search-results{width:90vw;right:-1rem}}
footer.site{border-top:1px solid var(--line);padding:1rem 2rem;font-size:.85rem;color:var(--muted);display:flex;flex-wrap:wrap;gap:.5rem 1.5rem;max-width:1440px;width:100%;margin:0 auto}
.page.portal{display:block;max-width:1040px}.portal-description{font-size:1.1rem;color:var(--muted);margin:0 0 1.5rem}
.site-cards{list-style:none;margin:2rem 0 0;padding:0;display:grid;grid-template-columns:repeat(auto-fill,minmax(16rem,1fr));gap:1rem}.site-cards li{padding:1rem 1.2rem;border:1px solid var(--line);border-radius:.6rem;background:var(--panel)}.site-cards a{font-weight:600;font-size:1.1rem}.site-cards p{margin:.4rem 0 0;color:var(--muted)}
.site-index ul{padding-left:1.2rem}.site-index li{margin:.2rem 0}.site-index .index-headings{color:var(--muted);font-size:.9rem}.site-index .index-description{margin:.1rem 0 .3rem;color:var(--muted)}
@media(max-width:700px){header.site{padding:.8rem 1rem;gap:.6rem 1rem}nav.links{margin-left:0}.page{display:block;padding:1rem}
.nav-switch{display:block;position:absolute;opacity:0;width:1px;height:1px}.nav-toggle{display:inline-block;border:1px solid var(--line);border-radius:.4rem;padding:.45rem .8rem;margin-bottom:1rem;background:var(--panel);cursor:pointer}.nav-switch:focus-visible+.nav-toggle{outline:3px solid var(--accent)}
.site-select ul{max-width:calc(100vw - 2rem)}.site-cards{grid-template-columns:minmax(0,1fr)}
aside.sidebar{display:none;position:static;max-height:none;margin-bottom:1.5rem;padding:1rem;border:1px solid var(--line);border-radius:.5rem;background:var(--panel)}.nav-switch:checked~aside.sidebar{display:block}footer.site{padding:1rem}}
/* Data-only home pages and native section menus. */
.tab-group{display:flex;align-items:center;position:relative}
.tab-menu{margin:0;padding:0;border:0;background:none}.tab-menu>summary{display:flex;align-items:center;gap:.4rem;list-style:none;cursor:pointer;font-weight:inherit;white-space:nowrap}.tab-menu>summary::-webkit-details-marker{display:none}.tab-menu[open]>summary{margin:0}.tab-menu>summary:hover,.tab-link:hover{color:var(--accent);text-decoration:none}.tab-menu>summary .nav-chevron{width:12px;height:12px;transform:rotate(90deg)}.tab-menu[open]>summary .nav-chevron{transform:rotate(-90deg)}
.tab-menu>ul{position:absolute;left:0;top:100%;z-index:7;list-style:none;min-width:16rem;max-width:min(24rem,90vw);max-height:75vh;overflow:auto;background:var(--panel);border:1px solid var(--line);border-radius:.65rem;box-shadow:0 .6rem 1.8rem #0003;padding:.5rem;margin:.3rem 0}
.tab-menu li{list-style:none}.tab-menu li a{display:block;padding:.4rem .6rem;border-radius:.35rem;color:var(--text)}.tab-menu li a:hover,.tab-menu li a[aria-current=page]{background:var(--tint);text-decoration:none}.tab-menu li a[aria-current=page]{color:var(--accent);font-weight:600}.tab-menu li ul{padding-left:.8rem}.tab-menu .nav-group>summary{padding:.4rem .6rem}
.nav-split{position:relative;margin:.4rem 0}.nav-split>a[href]{padding-inline-end:2.6rem;font-weight:600}.nav-split>.nav-group{margin:0}.nav-split>.nav-group>summary{position:absolute;top:0;inset-inline-end:0;width:2.3rem;height:2.2rem;margin:0;padding:0;justify-content:center}.tab-link+.tab-menu>summary{padding-inline:.45rem;min-height:1.6rem;border-bottom-color:transparent}
.page.landing{display:block;max-width:1440px;padding-top:3rem}.landing>.sidebar,.landing>.nav-toggle,.landing>.nav-switch,.landing main>.pager{display:none}.landing article>h2,.landing article>p,.landing article>ul,.landing article>figure{max-width:70rem;margin-left:auto;margin-right:auto}
.home-hero{display:grid;grid-template-columns:minmax(0,1.15fr) minmax(0,1fr);align-items:center;gap:3rem;padding:1rem 0 3rem}.home-hero h1{font-size:clamp(2.4rem,4vw,4rem);line-height:1.15;letter-spacing:-.04em}.home-name{display:block;color:var(--accent);margin-bottom:.5rem}.home-tagline{font-size:clamp(1.1rem,1.7vw,1.6rem);line-height:1.55;color:var(--muted)}.home-image img{display:block;width:100%;max-height:30rem;object-fit:contain}.home-actions{display:flex;flex-wrap:wrap;gap:.75rem;margin-top:1.8rem}.home-action{display:inline-block;padding:.6rem 1.1rem;border-radius:2rem;background:var(--tint);font-weight:600}.home-action.brand{background:var(--accent);color:var(--bg);font-size:inherit}.home-features{display:grid;grid-template-columns:repeat(auto-fit,minmax(15rem,1fr));gap:1rem;margin:1rem 0 3rem}.home-feature{padding:1.5rem;border-radius:.8rem;background:var(--tint)}.home-feature h2{font-size:1rem;margin:0;padding:0;border:0}.home-feature p{color:var(--muted);margin:.6rem 0 0}
@media(max-width:700px){.tab-group{position:static}.tab-menu>ul{left:1rem;right:1rem;top:auto;max-width:none}}
@media(max-width:800px){.home-hero{grid-template-columns:minmax(0,1fr);gap:1.5rem}.home-image img{max-height:18rem}.page.landing{padding-top:1.5rem}}

:root[data-theme=light]{color-scheme:light;--bg:#fafbfd;--panel:#fff;--text:#18212b;--muted:#59636d;--line:#d9e0e7;--accent:#145ea8;--tint:#edf4fb}
:root[data-theme=dark]{color-scheme:dark;--bg:#131920;--panel:#1b242e;--text:#dce5ed;--muted:#a5b1be;--line:#344251;--accent:#7db8ee;--tint:#263e53}
.theme-toggle,.diagram-expand,.diagram-close{font:inherit;color:var(--text);background:var(--panel);border:1px solid var(--line);border-radius:.5rem;padding:.3rem .6rem;cursor:pointer}button:focus-visible{outline:3px solid var(--accent);outline-offset:3px}
figure.mermaid{position:relative}.diagram-expand{display:block;margin:0 0 .5rem auto}.diagram-dialog{color:var(--text);background:var(--bg);border:1px solid var(--line);border-radius:.7rem;padding:1rem;width:calc(100vw - 2rem);height:calc(100vh - 2rem);max-width:none;max-height:none}.diagram-dialog::backdrop{background:#0009}.diagram-close{display:block;margin-left:auto}.diagram-dialog picture{display:flex;height:calc(100% - 3rem);overflow:auto}.diagram-dialog img{margin:auto;width:100%;height:100%;object-fit:contain;max-width:none}.diagram-open{font-size:.85rem}

.theme-picker:not([hidden]){display:block;position:relative;margin:0;padding:0;border:0;background:none;flex-shrink:0}
)CSS" R"CSS(.theme-trigger{display:flex;align-items:center;justify-content:center;list-style:none;width:30px;height:30px;padding:6px;border:1px solid var(--line);border-radius:50%;background:var(--tint);color:var(--muted);cursor:pointer}.theme-trigger::-webkit-details-marker{display:none}.theme-picker[open]>.theme-trigger{margin-bottom:0;color:var(--accent)}.theme-trigger:hover{color:var(--text);background:var(--panel)}
.theme-options{position:absolute;right:0;top:calc(100% + .45rem);z-index:8;display:flex;gap:2px;padding:3px;border:1px solid var(--line);border-radius:999px;background:var(--panel);box-shadow:0 .25rem 1rem #0002}
.theme-toggle,.icon-button{display:inline-flex;align-items:center;justify-content:center;width:30px;height:30px;padding:6px;border:0;border-radius:50%;background:transparent;color:var(--muted);cursor:pointer;line-height:1;transition:background .15s,color .15s,box-shadow .15s}
.theme-trigger svg,.theme-toggle svg,.icon-button svg{display:block;width:18px;height:18px;fill:none;stroke:currentColor;stroke-width:1.7;stroke-linecap:round;stroke-linejoin:round;pointer-events:none}
.header-icon{background:var(--tint);border:1px solid var(--line)}.github-link svg{fill:currentColor;stroke:none}
.theme-toggle:hover,.icon-button:hover{background:var(--panel);color:var(--text);text-decoration:none}.theme-toggle[aria-pressed=true]{background:var(--panel);color:var(--accent);box-shadow:0 1px 4px #0002}
figure.mermaid{padding-top:3rem}.diagram-tools{display:flex;gap:3px;position:absolute;right:.55rem;top:.5rem}.diagram-tools .icon-button{margin:0;background:var(--tint);border-radius:.45rem}.diagram-tools .icon-button:hover{background:var(--line);color:var(--text)}.diagram-close{display:flex;width:34px;height:34px;margin:0 0 .5rem auto;background:var(--tint);border-radius:.5rem}
@media(prefers-reduced-motion:reduce){.theme-toggle,.icon-button{transition:none}}
.site-select,.lang-select{margin:0;padding:0;border:0;border-radius:0}.lang-select{position:relative;font-size:.92rem}.lang-select>summary{display:inline-flex;align-items:center;gap:.35rem;padding:.25rem .7rem;border:1px solid var(--line);border-radius:1rem;cursor:pointer;list-style:none;white-space:nowrap;color:var(--text)}
.lang-select>summary::-webkit-details-marker{display:none}.lang-select>summary:hover{background:var(--tint)}
.lang-select ul{position:absolute;right:0;top:calc(100% + .35rem);z-index:6;min-width:100%;width:max-content;margin:0;padding:.3rem;list-style:none;background:var(--panel);border:1px solid var(--line);border-radius:.6rem;box-shadow:0 .6rem 1.8rem #0003}
.lang-select li a{display:block;padding:.4rem .7rem;border-radius:.4rem;color:var(--text)}.lang-select li a:hover,.lang-select li a:focus-visible{background:var(--tint);text-decoration:none}.lang-select li a[aria-current=true]{color:var(--accent);font-weight:600}
.page.no-sidebar{grid-template-columns:minmax(0,1fr);max-width:1100px}.layout-home .page.no-sidebar{max-width:1240px}
.fallback-notice{margin:0 0 1.25rem;padding:.6rem .9rem;border:1px dashed var(--line);border-radius:.4rem;color:var(--muted);font-size:.92rem}
nav.page-tags{display:flex;flex-wrap:wrap;align-items:baseline;gap:.5rem;margin:2rem 0 0;font-size:.9rem;color:var(--muted)}nav.page-tags ul{display:flex;flex-wrap:wrap;gap:.4rem;margin:0;padding:0;list-style:none}
nav.page-tags a,.tag-list a{display:inline-block;padding:.1rem .6rem;border:1px solid var(--line);border-radius:1rem;background:var(--panel)}nav.page-tags a:hover,.tag-list a:hover{background:var(--tint);text-decoration:none}
.tag-list{list-style:none;padding:0;display:flex;flex-wrap:wrap;gap:.6rem 1rem}.tag-count{color:var(--muted);font-size:.85rem}.tagged-pages li{margin:.4rem 0}
[dir=rtl] nav.links,[dir=rtl] .search{margin-left:0;margin-right:auto}[dir=rtl] aside li ul,[dir=rtl] .nav-group>ul{padding-left:0;padding-right:.8rem}[dir=rtl] .tab-menu>ul,[dir=rtl] .site-select ul{left:auto;right:0}[dir=rtl] blockquote,[dir=rtl] .alert{border-left:0;border-right:4px solid var(--alert,var(--line));padding-left:1rem;padding-right:1rem}[dir=rtl] nav.pager .next{margin-left:0;margin-right:auto;text-align:left}[dir=rtl] .lang-select ul,[dir=rtl] .search-results,[dir=rtl] .theme-options{right:auto;left:0}[dir=rtl] .diagram-tools{right:auto;left:.55rem}[dir=rtl] article a.heading-anchor{margin-left:0;margin-right:.35rem}[dir=rtl] .page.has-outline>.outline{padding-left:0;padding-right:.9rem;border-left:0;border-right:1px solid var(--line)}[dir=rtl] .page.has-outline>.outline li ul{padding-left:0;padding-right:.75rem}
@media(max-width:700px){.lang-select ul{right:auto;left:0}}
@media print{header.site,.site-select,.lang-select,.theme-picker,aside.sidebar,nav.outline,nav.pager,footer.site,.nav-toggle,.skip-link{display:none}.page{display:block;padding:0}}
.home-feature-icon{display:block;font-size:1.6rem;line-height:1;margin-bottom:.6rem}a.home-feature{display:block;color:var(--text);border:1px solid transparent}a.home-feature:hover{border-color:var(--accent);text-decoration:none}
)CSS" R"CSS(.search-result.is-active{background:var(--tint);outline:2px solid var(--accent);outline-offset:-2px}
.search-result mark{background:var(--tint);color:var(--accent);padding:0 .15em;border-radius:.2rem;font-weight:600}
.outline a{display:block;padding:.24rem .55rem;border-radius:.3rem;color:var(--muted);font-size:.86rem;text-decoration:none}
.outline a:hover{color:var(--text);background:var(--tint);text-decoration:none}
.outline a.is-active{color:var(--accent);background:var(--tint);font-weight:600}
article :is(h2,h3,h4,h5,h6)[id]{position:relative}
article a.heading-anchor{margin-left:.35rem;color:var(--muted);text-decoration:none;font-weight:400;opacity:0;transition:opacity .12s ease}
article :is(h2,h3,h4,h5,h6)[id]:hover a.heading-anchor,article a.heading-anchor:focus-visible{opacity:1}
@media(hover:none){article a.heading-anchor{opacity:.65}}
@media(min-width:1180px){.page.has-outline{grid-template-columns:minmax(220px,16rem) minmax(0,1fr) minmax(190px,14rem);gap:2.25rem}.page.has-outline.outline-only{grid-template-columns:minmax(0,1fr) minmax(190px,14rem);max-width:1240px}.page.has-outline.outline-only>aside.sidebar{display:none}.page.has-outline>.outline{position:sticky;top:1rem;align-self:start;max-height:calc(100vh - 2rem);overflow:auto;padding-left:.9rem;border-left:1px solid var(--line);font-size:.86rem}.page.has-outline>.outline .side-title:first-child{margin-top:0}.page.has-outline>.outline ul{list-style:none;margin:0;padding:0}.page.has-outline>.outline li ul{padding-left:.75rem}}
.diagram-toolbar{display:flex;align-items:center;justify-content:flex-end;gap:.35rem;margin-bottom:.5rem}
.diagram-zoom-btn{font:inherit;font-size:.8rem;color:var(--text);background:var(--tint);border:1px solid var(--line);border-radius:.4rem;padding:.25rem .55rem;cursor:pointer}
.diagram-zoom-btn:hover{border-color:var(--accent);color:var(--accent)}
.diagram-toolbar .diagram-close{margin:0}
)CSS";

// Progressive enhancement: native disclosure menus need no script; these
// controls add persisted colour choice, 3-column outline docking + scrollspy,
// heading anchor links, and a zoomable keyboard-accessible diagram dialog.
inline constexpr std::string_view kDocsUiScript = R"JS(
(function(){
  var ac=window.__ckdocsAbort||(window.AbortController?(window.__ckdocsAbort=new AbortController()):null),sig=ac?ac.signal:undefined;
  var sigOpt=sig?{signal:sig}:false,scrollOpt=sig?{passive:true,signal:sig}:{passive:true};
  var root=document.documentElement,picker=document.querySelector('.theme-picker'),buttons=document.querySelectorAll('[data-theme-choice]');
  var menus=[].filter.call(document.querySelectorAll('header.site details'),function(menu){return !menu.parentElement.closest('details');});
  menus.forEach(function(menu){menu.addEventListener('toggle',function(){if(menu.open)menus.forEach(function(other){if(other!==menu)other.open=false;});});});
  document.addEventListener('click',function(event){menus.forEach(function(menu){if(menu.open&&!menu.contains(event.target))menu.open=false;});},sigOpt);
  document.addEventListener('keydown',function(event){if(event.key==='Escape')menus.forEach(function(menu){if(menu.open){menu.open=false;menu.querySelector('summary').focus();}});},sigOpt);
  function theme(value){
    if(value==='light'||value==='dark')root.setAttribute('data-theme',value);
    else root.removeAttribute('data-theme');
    document.querySelectorAll('source[media][data-theme-media]').forEach(function(source){
      source.media=value==='dark'?'all':value==='light'?'not all':source.getAttribute('data-theme-media');
    });
    buttons.forEach(function(button){
      var selected=button.getAttribute('data-theme-choice')===value;
      button.setAttribute('aria-pressed',String(selected));
      if(selected&&picker){var trigger=picker.querySelector('summary'),label=(picker.getAttribute('data-label')||'Colour theme')+': '+(button.title||value);trigger.replaceChildren(button.querySelector('svg').cloneNode(true));trigger.setAttribute('aria-label',label);trigger.title=label;}
    });
  }
  document.querySelectorAll('source[media="(prefers-color-scheme: dark)"]').forEach(function(source){source.setAttribute('data-theme-media',source.media);});
  var choice='system';try{choice=localStorage.getItem('ckdocs-theme')||'system';}catch(e){}
  if(['system','light','dark'].indexOf(choice)<0)choice='system';
  theme(choice);
  if(picker){picker.hidden=false;buttons.forEach(function(button){button.onclick=function(){choice=button.getAttribute('data-theme-choice');theme(choice);picker.open=false;picker.querySelector('summary').focus();try{localStorage.setItem('ckdocs-theme',choice);}catch(e){}};});}
  var page=document.querySelector('.page:not(.no-sidebar):not(.landing)'),sidebar=page?page.querySelector('aside.sidebar'):null,outline=sidebar?sidebar.querySelector('nav.outline'):null;
  if(page&&sidebar&&outline&&window.matchMedia){
    var mq=window.matchMedia('(min-width:1180px)');
    function syncOutline(){
      if(mq.matches){if(outline.parentNode!==page){page.appendChild(outline);page.classList.add('has-outline');if(!sidebar.children.length)page.classList.add('outline-only');}}
      else{if(outline.parentNode!==sidebar){sidebar.appendChild(outline);page.classList.remove('has-outline','outline-only');}}
    }
    syncOutline();
    if(mq.addEventListener)mq.addEventListener('change',syncOutline,sigOpt);
  }
  if(outline){
    var links=[].slice.call(outline.querySelectorAll('a')),targets=[];
    links.forEach(function(a){
      var h=a.getAttribute('href');
      if(h&&h.charAt(0)==='#'){var el=document.getElementById(h.slice(1));if(el)targets.push({link:a,el:el});}
    });
    if(targets.length){
      function spy(){
        var active=targets[0];
        if(window.innerHeight+window.scrollY>=document.documentElement.scrollHeight-2){active=targets[targets.length-1];}
        else{for(var i=0;i<targets.length;i++){if(targets[i].el.getBoundingClientRect().top<=96)active=targets[i];else break;}}
        targets.forEach(function(t){var on=t===active;t.link.classList.toggle('is-active',on);if(on)t.link.setAttribute('aria-current','location');else t.link.removeAttribute('aria-current');});
      }
      window.addEventListener('scroll',spy,scrollOpt);
      spy();
    }
  }
  document.querySelectorAll('article h2[id],article h3[id],article h4[id],article h5[id],article h6[id]').forEach(function(h){
    if(h.querySelector('.heading-anchor'))return;
    var a=document.createElement('a');a.className='heading-anchor';a.setAttribute('href','#'+h.id);a.setAttribute('aria-label','Permalink: '+(h.textContent||h.id));a.textContent='#';
    h.appendChild(a);
  });
  document.querySelectorAll('figure.mermaid').forEach(function(figure){
    var picture=figure.querySelector('picture');if(!picture||!window.HTMLDialogElement)return;
    var body=document.body,expandLabel=body.getAttribute('data-diagram-expand')||'Expand diagram',closeLabel=body.getAttribute('data-diagram-close')||'Close diagram',zoomOutLabel=body.getAttribute('data-diagram-zoom-out')||'Zoom out',zoomResetLabel=body.getAttribute('data-diagram-zoom-reset')||'Reset zoom',zoomInLabel=body.getAttribute('data-diagram-zoom-in')||'Zoom in';
    var expand=document.createElement('button');expand.type='button';expand.className='icon-button diagram-expand';expand.setAttribute('aria-label',expandLabel);expand.title=expandLabel;expand.innerHTML='<svg viewBox="0 0 24 24" aria-hidden="true"><path d="M8 3H3v5m0-5 7 7m6-7h5v5m0-5-7 7M3 16v5h5m-5 0 7-7m11 2v5h-5m5 0-7-7"/></svg>';
    expand.onclick=function(){
      var dialog=document.createElement('dialog');dialog.className='diagram-dialog';dialog.setAttribute('aria-label',expandLabel);
      var bar=document.createElement('div');bar.className='diagram-toolbar';
      var clone=picture.cloneNode(true),img=clone.querySelector('img'),scale=100;
      function applyZoom(next){scale=Math.max(50,Math.min(300,next));resetBtn.textContent=scale+'%';if(img){if(scale===100){img.style.width='100%';img.style.height='100%';img.style.objectFit='contain';}else{img.style.width=scale+'%';img.style.height='auto';img.style.objectFit='';}}}
      var outBtn=document.createElement('button');outBtn.type='button';outBtn.className='diagram-zoom-btn';outBtn.textContent='−';outBtn.setAttribute('aria-label',zoomOutLabel);outBtn.title=zoomOutLabel;outBtn.onclick=function(){applyZoom(scale-25);};
      var resetBtn=document.createElement('button');resetBtn.type='button';resetBtn.className='diagram-zoom-btn';resetBtn.textContent='100%';resetBtn.setAttribute('aria-label',zoomResetLabel);resetBtn.title=zoomResetLabel;resetBtn.onclick=function(){applyZoom(100);};
      var inBtn=document.createElement('button');inBtn.type='button';inBtn.className='diagram-zoom-btn';inBtn.textContent='+';inBtn.setAttribute('aria-label',zoomInLabel);inBtn.title=zoomInLabel;inBtn.onclick=function(){applyZoom(scale+25);};
      var close=document.createElement('button');close.type='button';close.className='icon-button diagram-close';close.setAttribute('aria-label',closeLabel);close.title=closeLabel;close.innerHTML='<svg viewBox="0 0 24 24" aria-hidden="true"><path d="m6 6 12 12M18 6 6 18"/></svg>';
      close.onclick=function(){dialog.close();};
      bar.appendChild(outBtn);bar.appendChild(resetBtn);bar.appendChild(inBtn);bar.appendChild(close);
      dialog.appendChild(bar);dialog.appendChild(clone);document.body.appendChild(dialog);
      clone.addEventListener('wheel',function(e){if(e.ctrlKey||e.metaKey){e.preventDefault();applyZoom(scale+(e.deltaY<0?25:-25));}},{passive:false});
      dialog.addEventListener('close',function(){dialog.remove();expand.focus();},{once:true});dialog.showModal();close.focus();
    };figure.querySelector('.diagram-tools').appendChild(expand);
  });
})();
)JS";

// The opt-in search box's own behaviour (site.search / `search: true`):
// fetches the generated search-index.json lazily (on first focus or
// keystroke, not on page load), filters it client-side by whitespace-separated
// tokens, highlights matched substrings with <mark>, supports ArrowUp/ArrowDown/
// Enter keyboard navigation, and lists matches linking straight to their page
// and section; a page whose title, description or tags match is listed first.
inline constexpr std::string_view kDocsSearchScript = R"JS(
(function(){
  var input=document.getElementById('ckdocs-search');
  if(!input)return;
  var ac=window.__ckdocsAbort||(window.AbortController?(window.__ckdocsAbort=new AbortController()):null),sig=ac?ac.signal:undefined,sigOpt=sig?{signal:sig}:false;
  var form=input.closest('form'),toggle=form.querySelector('.search-toggle');
  if(!toggle)return;
  toggle.hidden=false;
  var openLabel=toggle.getAttribute('data-open-label')||'Open search',closeLabel=toggle.getAttribute('data-close-label')||'Close search';
  var emptyLabel=input.getAttribute('data-empty-label')||'No matching pages',errorLabel=input.getAttribute('data-error-label')||'Search index unavailable';
  function open(){input.hidden=false;toggle.setAttribute('aria-expanded','true');toggle.setAttribute('aria-label',closeLabel);input.focus();load().then(function(){render(input.value)});}
  function close(focus){input.hidden=true;toggle.setAttribute('aria-expanded','false');toggle.setAttribute('aria-label',openLabel);clear();if(focus)toggle.focus();}
  toggle.addEventListener('click',function(){if(input.hidden)open();else close(true);});
  document.addEventListener('keydown',function(event){
    if((event.metaKey||event.ctrlKey)&&event.key.toLowerCase()==='k'){event.preventDefault();open();}
    else if(event.key==='Escape'&&!input.hidden){event.preventDefault();close(true);}
  },sigOpt);
  var root=input.getAttribute('data-index').replace('search-index.json','');
  var results=document.getElementById('ckdocs-search-results');
  var data=null,loading=null,failed=false,activeIdx=-1;
  function load(){
    if(data||loading)return loading;
    loading=fetch(input.getAttribute('data-index')).then(function(r){if(!r.ok)throw new Error(r.status);return r.json()})
      .then(function(j){data=j.pages||[];failed=false;})['catch'](function(){data=[];failed=true;});
    return loading;
  }
  function clear(){results.textContent='';results.hidden=true;activeIdx=-1;}
  function encPath(p){return String(p||'').split('/').map(encodeURIComponent).join('/');}
  function highlight(node,text,tokens){
    if(!text||!tokens.length){node.textContent=text||'';return;}
    var lower=text.toLowerCase(),pos=0;
    while(pos<text.length){
      var bestAt=-1,bestLen=0;
      for(var t=0;t<tokens.length;t++){
        var tok=tokens[t];if(!tok)continue;
        var at=lower.indexOf(tok,pos);
        if(at!==-1&&(bestAt===-1||at<bestAt||(at===bestAt&&tok.length>bestLen))){bestAt=at;bestLen=tok.length;}
      }
      if(bestAt===-1){node.appendChild(document.createTextNode(text.slice(pos)));break;}
      if(bestAt>pos)node.appendChild(document.createTextNode(text.slice(pos,bestAt)));
      var m=document.createElement('mark');m.textContent=text.slice(bestAt,bestAt+bestLen);node.appendChild(m);
      pos=bestAt+bestLen;
    }
  }
  function add(href,text,summary,tokens){
    var link=document.createElement('a');
    link.className='search-result';
    link.setAttribute('role','option');
    link.setAttribute('aria-selected','false');
    link.href=root+href;
    var title=document.createElement('b');
    highlight(title,text,tokens);
    var excerpt=document.createElement('span');
    highlight(excerpt,summary,tokens);
    link.appendChild(title);
    link.appendChild(excerpt);
    results.appendChild(link);
  }
  function showStatus(msg){
    var note=document.createElement('p');
    note.className='search-status';
    note.setAttribute('role','status');
    note.textContent=msg;
    results.appendChild(note);
    results.hidden=false;
  }
  function matchesAll(haystack,tokens){
    var lower=haystack.toLowerCase();
    for(var i=0;i<tokens.length;i++){if(lower.indexOf(tokens[i])===-1)return false;}
    return true;
  }
  function setActive(next){
    var items=results.querySelectorAll('.search-result');
    if(!items.length){activeIdx=-1;return;}
    activeIdx=(next+items.length)%items.length;
    for(var i=0;i<items.length;i++){var on=i===activeIdx;items[i].classList.toggle('is-active',on);items[i].setAttribute('aria-selected',String(on));}
    if(items[activeIdx].scrollIntoView)items[activeIdx].scrollIntoView({block:'nearest'});
  }
  function render(query){
    clear();
    if(input.hidden||!query||!data)return;
    var tokens=query.toLowerCase().trim().split(/\s+/).filter(Boolean);
    if(!tokens.length)return;
    if(failed){showStatus(errorLabel);return;}
    var shown=0;
    for(var i=0;i<data.length&&shown<20;i++){
      var page=data[i],sections=page.sections||[],desc=page.description||'',tags=(page.tags||[]).join(', '),baseUrl=encPath(page.url);
      var whole=(desc||tags||!sections.length)&&matchesAll(page.title+' '+desc+' '+tags,tokens);
      if(whole){add(baseUrl,page.title,desc||tags,tokens);shown++}
      for(var j=0;j<sections.length&&shown<20;j++){
        var s=sections[j];
        if(whole&&!s.heading)continue;
        if(!matchesAll(page.title+' '+s.heading+' '+s.excerpt,tokens))continue;
        add(baseUrl+(s.anchor?'#'+encodeURIComponent(s.anchor):''),s.heading?page.title+' – '+s.heading:page.title,s.excerpt||desc,tokens);
        shown++;
      }
    }
    if(shown===0){showStatus(emptyLabel);return;}
    results.hidden=false;
    setActive(0);
  }
  input.addEventListener('focus',load);
  input.addEventListener('input',function(){
    var query=input.value;
    load().then(function(){render(query)});
  });
  input.addEventListener('keydown',function(e){
    if(results.hidden)return;
    var items=results.querySelectorAll('.search-result');
    if(!items.length)return;
    if(e.key==='ArrowDown'){e.preventDefault();setActive(activeIdx+1);}
    else if(e.key==='ArrowUp'){e.preventDefault();setActive(activeIdx<=0?items.length-1:activeIdx-1);}
    else if(e.key==='Enter'&&activeIdx>=0&&items[activeIdx]){e.preventDefault();var dest=items[activeIdx].href;close(false);window.location.href=dest;}
  });
  results.addEventListener('click',function(e){if(e.target.closest&&e.target.closest('.search-result'))close(false);});
  document.addEventListener('click',function(e){
    if(!form.contains(e.target)&&!input.hidden)close(false);
  },sigOpt);
})();
)JS";

// Every page's small behaviour script: a copy button on each code block of
// the article. The buttons are made here, so a visitor without scripting
// never sees one that does nothing. The copied text is the code as written:
// without line numbers, and without lines a diff marks as removed. Where the
// browser refuses to copy, the code is selected instead. The labels come
// from the page's own data attributes (its language's text).
inline constexpr std::string_view kDocsCodeScript = R"JS(
(function(){
  var body=document.body,label=body.getAttribute('data-copy-label')||'Copy code',done=body.getAttribute('data-copied-label')||'Copied';
  function text(pre){
    var code=pre.querySelector('code')||pre,lines=code.querySelectorAll('.line');
    if(!lines.length)return code.textContent;
    var out=[];
    for(var i=0;i<lines.length;i++){
      if(lines[i].classList.contains('remove'))continue;
      var copy=lines[i].cloneNode(true),number=copy.querySelector('.line-number');
      if(number)number.parentNode.removeChild(number);
      out.push(copy.textContent);
    }
    return out.join('\n')+'\n';
  }
  // The selection-based copy, for pages the Clipboard API is not open to
  // (file://, or a browser that refuses it).
  function legacy(value){
    return new Promise(function(resolve,reject){
      var area=document.createElement('textarea');
      area.value=value;area.setAttribute('readonly','');area.style.position='fixed';area.style.opacity='0';
      body.appendChild(area);area.select();
      try{document.execCommand('copy')?resolve():reject(new Error('copy'))}catch(e){reject(e)}
      body.removeChild(area);
    });
  }
  function write(value){
    if(navigator.clipboard&&window.isSecureContext)return navigator.clipboard.writeText(value)['catch'](function(){return legacy(value)});
    return legacy(value);
  }
  var blocks=document.querySelectorAll('article pre');
  for(var i=0;i<blocks.length;i++){
    (function(pre){
      var holder=pre.parentNode;
      if(!holder.classList||!holder.classList.contains('code-block')){
        holder=document.createElement('div');holder.className='code-wrap';
        pre.parentNode.insertBefore(holder,pre);holder.appendChild(pre);
      }
      var button=document.createElement('button'),timer=0;
      button.type='button';button.className='code-copy';button.textContent=label;
      button.addEventListener('click',function(){
        write(text(pre)).then(function(){
          button.textContent=done;button.classList.add('copied');
          clearTimeout(timer);timer=setTimeout(function(){button.textContent=label;button.classList.remove('copied')},2000);
        },function(){
          // Copying is refused here: select the code, so the reader's own
          // copy shortcut takes it.
          var range=document.createRange(),selection=window.getSelection();
          range.selectNodeContents(pre.querySelector('code')||pre);selection.removeAllRanges();selection.addRange(range);
        });
      });
      holder.appendChild(button);
    })(blocks[i]);
  }
})();
)JS";

}  // namespace ckgit
