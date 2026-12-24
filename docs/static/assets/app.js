(() => {
  const siteRoot = new URL("../", document.currentScript.src);
  if (/^https?:$/.test(location.protocol) && location.pathname.endsWith("/index.html")) {
    history.replaceState(history.state, "", `./${location.search}${location.hash}`);
  }

  const root = document.documentElement;
  const savedTheme = localStorage.getItem("baf-theme");
  const systemDark = window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches;
  const initialTheme = savedTheme || (systemDark ? "dark" : "light");
  root.setAttribute("data-theme", initialTheme);

  const SEARCH_INDEX = [
    { title: "Quick Start & Installation", page: "Home", url: "./#quick-start", desc: "Install the prebuilt Baf release on Linux x86-64 or ARM64." },
    { title: "Hello, Baf", page: "Guide", url: "./guide/#hello-world", desc: "Use baf new to create baf.toml and main.baf, then run your first program." },
    { title: "CLI Commands", page: "Guide", url: "./guide/#cli", desc: "baf new, baf build, baf run, baf test, baf bench, baf check, baf version, debug vs optimized profiles." },
    { title: "Packages & baf.toml", page: "Guide", url: "./guide/#packages", desc: "Project manifests, package-private defaults, Git dependencies in .baf/deps/." },
    { title: "Types & Declarations", page: "Guide", url: "./guide/#types", desc: "i8..i64, u8..u64, f32, f64, bool, str, any, slices, maps, structs, pointers." },
    { title: "Control Flow & switch", page: "Guide", url: "./guide/#control-flow", desc: "if/else, for/range loops, non-fallthrough switch, tagless switch, defer." },
    { title: "Functions, Methods & Closures", page: "Guide", url: "./guide/#functions", desc: "Explicit return types, void, multi-return tuples, receivers, arrow closures, bound methods." },
    { title: "Generics & Implicit Interfaces", page: "Guide", url: "./guide/#generics", desc: "Monomorphized <T>, comparable, ordered, number, integer and float constraints, implicit interfaces, Mapper<T>." },
    { title: "Error Handling: try, catch, or", page: "Guide", url: "./guide/#errors", desc: "error interface, try propagation, catch blocks, or fallbacks for maps/ptrs/tuples." },
    { title: "Dynamic Values: any & unbox<T>", page: "Guide", url: "./guide/#dynamic-any", desc: "Runtime type-safe boxing and unboxing with unbox<T>(val)." },
    { title: "Attributes & comptime", page: "Guide", url: "./guide/#comptime", desc: "attr type structs, @Attr annotations, comptime if, comptime for fields_of<T>()." },
    { title: "Structured Concurrency (task)", page: "Guide", url: "./guide/#concurrency", desc: "task.scope, task.with_timeout, task.supervise, task.shield, s.spawn, M:N netpoller." },
    { title: "Dates, Times & Time Zones", page: "Guide", url: "./guide/#time", desc: "time.Date, DateTime, strftime layouts, parse_duration, and zones with time/tz." },
    { title: "Compression & Archives", page: "Guide", url: "./guide/#archives", desc: "compress/zstd, gzip, zlib and flate, and reading and writing archive/zip and archive/tar." },
    { title: "Memory & Garbage Collection", page: "Guide", url: "./guide/#gc", desc: "Precise shadow-stack mark-and-sweep GC, escape analysis, BafGcFrame." },
    { title: "Testing & Benchmarking", page: "Guide", url: "./guide/#testing", desc: "xxx.test.baf and xxx.bench.baf files, testing.T, t.equal, subtests, t.temp_dir, t.skip, bench.B, baf test, baf bench." },
    { title: "Strings, Slices & Iterators", page: "Guide", url: "./guide/#collections", desc: "slices.sort, binary_search, compact, cmp.compare, iter.map, filter, take, zip, collect, strings.fields, replace, lines." },
    { title: "Automatic HTTPS", page: "Guide", url: "./autocert/", desc: "Deploy net/acme/autocert: challenges, firewalls, staging, rate limits, certbot migration." },
    { title: "Language Specification", page: "Spec", url: "./spec/", desc: "Formal specification of Baf lexical rules, types, operators, runtime, and CLI." },
    ...(globalThis.BAF_STDLIB_SEARCH || [])
  ];

  // Baf syntax highlighter
  const KEYWORDS = new Set([
    "import", "pub", "extern", "intrinsic", "fn", "type", "struct", "interface",
    "map", "range", "var", "const", "if", "else", "for", "return", "break",
    "continue", "switch", "case", "default", "defer", "attr", "comptime",
    "true", "false", "nil", "try", "catch", "or", "baf"
  ]);
  const TYPES = new Set([
    "void", "bool", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64",
    "f32", "f64", "str", "any", "error", "comparable"
  ]);
  const BUILTINS = new Set([
    "len", "cap", "new", "make", "append", "grow", "shrink", "copy", "delete", "panic", "unbox",
    "fields_of", "attrs_of", "elem_of", "key_of", "val_of", "is_same", "implements",
    "has_attr", "type_attr", "is_bool", "is_signed", "is_unsigned", "is_int",
    "is_float", "is_string", "is_struct", "is_slice", "is_map", "is_ptr", "is_interface"
  ]);

  function escapeHtml(s) {
    return s.replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
  }

  function highlightBaf(src) {
    let out = "";
    let i = 0;
    const n = src.length;
    while (i < n) {
      const ch = src[i];
      // Line comment
      if (ch === "/" && src[i + 1] === "/") {
        let j = i + 2;
        while (j < n && src[j] !== "\n") j++;
        out += `<span class="syn-com">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Block comment
      if (ch === "/" && src[i + 1] === "*") {
        let j = i + 2;
        while (j < n && !(src[j] === "*" && src[j + 1] === "/")) j++;
        j = Math.min(n, j + 2);
        out += `<span class="syn-com">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // String literal
      if (ch === '"') {
        let j = i + 1;
        while (j < n) {
          if (src[j] === "\\") { j += 2; continue; }
          if (src[j] === '"') { j++; break; }
          j++;
        }
        out += `<span class="syn-str">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Raw string literal
      if (ch === "`") {
        const end = src.indexOf("`", i + 1);
        const j = end < 0 ? n : end + 1;
        out += `<span class="syn-str">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Char literal
      if (ch === "'") {
        let j = i + 1;
        while (j < n) {
          if (src[j] === "\\") { j += 2; continue; }
          if (src[j] === "'") { j++; break; }
          j++;
        }
        out += `<span class="syn-str">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Attribute @Name or @pkg.Name
      if (ch === "@") {
        let j = i + 1;
        while (j < n && /[A-Za-z0-9_.]/.test(src[j])) j++;
        out += `<span class="syn-attr">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Number
      if (/[0-9]/.test(ch)) {
        let j = i;
        if (src[j] === "0" && (src[j + 1] === "x" || src[j + 1] === "X")) {
          j += 2;
          while (j < n && /[0-9a-fA-F]/.test(src[j])) j++;
        } else {
          while (j < n && /[0-9]/.test(src[j])) j++;
          if (src[j] === "." && /[0-9]/.test(src[j + 1] || "")) {
            j++;
            while (j < n && /[0-9]/.test(src[j])) j++;
          }
          if (src[j] === "e" || src[j] === "E") {
            j++;
            if (src[j] === "+" || src[j] === "-") j++;
            while (j < n && /[0-9]/.test(src[j])) j++;
          }
        }
        out += `<span class="syn-num">${escapeHtml(src.slice(i, j))}</span>`;
        i = j;
        continue;
      }
      // Identifier / keyword / type
      if (/[A-Za-z_]/.test(ch)) {
        let j = i + 1;
        while (j < n && /[A-Za-z0-9_]/.test(src[j])) j++;
        const word = src.slice(i, j);
        if (KEYWORDS.has(word)) {
          out += `<span class="syn-kw">${word}</span>`;
        } else if (TYPES.has(word) || /^[A-Z][A-Za-z0-9]*$/.test(word)) {
          out += `<span class="syn-ty">${word}</span>`;
        } else if (BUILTINS.has(word) || src[j] === "(") {
          out += `<span class="syn-fn">${word}</span>`;
        } else {
          out += escapeHtml(word);
        }
        i = j;
        continue;
      }
      if (ch === "=" && src[i + 1] === ">") {
        out += `<span class="syn-kw">=&gt;</span>`;
        i += 2;
        continue;
      }
      if (ch === ":" && src[i + 1] === "=") {
        out += `<span class="syn-op">:=</span>`;
        i += 2;
        continue;
      }
      out += escapeHtml(ch);
      i++;
    }
    return out;
  }

  document.addEventListener("DOMContentLoaded", () => {
    // Theme toggle
    const themeBtn = document.getElementById("theme-toggle");
    const syncThemeIcon = () => {
      if (!themeBtn) return;
      const dark = root.getAttribute("data-theme") === "dark";
      themeBtn.setAttribute("aria-label", dark ? "Switch to light mode" : "Switch to dark mode");
      themeBtn.innerHTML = dark
        ? `<svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><circle cx="12" cy="12" r="4"/><path d="M12 2v2m0 16v2M4.93 4.93l1.41 1.41m11.32 11.32 1.41 1.41M2 12h2m16 0h2M4.93 19.07l1.41-1.41m11.32-11.32 1.41-1.41"/></svg>`
        : `<svg width="17" height="17" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2"><path d="M21 12.79A9 9 0 1 1 11.21 3 7 7 0 0 0 21 12.79z"/></svg>`;
    };
    syncThemeIcon();
    if (themeBtn) {
      themeBtn.addEventListener("click", () => {
        const next = root.getAttribute("data-theme") === "dark" ? "light" : "dark";
        root.setAttribute("data-theme", next);
        localStorage.setItem("baf-theme", next);
        syncThemeIcon();
      });
    }

    // Syntax highlight & copy buttons
    document.querySelectorAll("pre > code.language-baf").forEach((el) => {
      el.innerHTML = highlightBaf(el.textContent || "");
    });

    // Baffin wraps only titled fences; give plain ones the same box, labelled by language.
    document.querySelectorAll(".doc-main > pre:not(.api-signature)").forEach((pre) => {
      const language = pre.querySelector("code")?.className.replace("language-", "") || "";
      const block = document.createElement("div");
      block.className = "code-block";
      block.innerHTML = `<div class="code-header"><span>${escapeHtml(language === "baf" ? "Baf" : language)}</span></div>`;
      pre.replaceWith(block);
      block.appendChild(pre);
    });

    document.querySelectorAll(".code-header").forEach((header) => {
      if (header.querySelector(".copy-btn")) return;
      const btn = document.createElement("button");
      btn.className = "copy-btn";
      btn.type = "button";
      btn.textContent = "Copy";
      header.appendChild(btn);
    });

    document.querySelectorAll(".code-block").forEach((block) => {
      const btn = block.querySelector(".copy-btn");
      if (!btn || !block.querySelector("pre > code")) return;
      btn.addEventListener("click", async () => {
        const code = block.querySelector("pre[data-current] > code") || block.querySelector("pre > code");
        try {
          await navigator.clipboard.writeText(code.textContent || "");
          btn.textContent = "Copied";
          setTimeout(() => { btn.textContent = "Copy"; }, 1400);
        } catch {
          btn.textContent = "Failed";
        }
      });
    });

    // Homepage examples: advance every 5 s, except while someone is using them
    const showcase = document.querySelector(".showcase");
    if (showcase) {
      const interval = 5000;
      const track = showcase.querySelector(".showcase-track");
      const title = showcase.querySelector(".showcase-title");
      const slides = Array.from(track.children);
      const canHover = window.matchMedia("(hover: hover)").matches;
      const reducedMotion = window.matchMedia("(prefers-reduced-motion: reduce)");
      let current = 0;
      let target = null; // the position a button or the timer is scrolling to
      let advanceTimer;
      let settleTimer;

      // A copy of the last slide before the first, and of the first after the
      // last, lets wrapping around scroll on; slide i is at position i + 1.
      const addCopy = (slide, place) => {
        const copy = slide.cloneNode(true);
        copy.inert = true;
        track[place](copy);
      };
      addCopy(slides[slides.length - 1], "prepend");
      addCopy(slides[0], "append");

      const position = () => Math.round(track.scrollLeft / track.clientWidth);
      const scrollToPosition = (pos, behavior) => track.scrollTo({ left: pos * track.clientWidth, behavior });
      // Move from a copy to the slide it stands for, which looks the same.
      const leaveCopy = () => {
        const pos = target ?? position();
        if (pos === 0) scrollToPosition(slides.length, "instant");
        else if (pos === slides.length + 1) scrollToPosition(1, "instant");
      };
      const fitHeight = () => {
        // Reserve room for the tallest example, so the page does not move.
        const chrome = showcase.offsetHeight - track.offsetHeight;
        const tallest = Math.max(...slides.map((slide) => slide.offsetHeight));
        showcase.parentElement.style.minHeight = `${chrome + tallest}px`;
        track.style.height = `${slides[current].offsetHeight}px`;
      };
      const select = (index) => {
        current = index;
        fitHeight();
        title.textContent = slides[index].dataset.title;
        slides.forEach((slide, i) => slide.toggleAttribute("data-current", i === index));
      };
      const inUse = () => document.hidden || reducedMotion.matches ||
        showcase.getBoundingClientRect().bottom < 0 ||
        (canHover && showcase.matches(":hover")) || showcase.querySelector(":focus-visible");
      const schedule = () => {
        clearTimeout(advanceTimer);
        advanceTimer = setTimeout(() => { if (inUse()) schedule(); else go(1); }, interval);
      };
      const go = (step) => {
        leaveCopy();
        target = current + step + 1;
        select((current + step + slides.length) % slides.length);
        scrollToPosition(target, reducedMotion.matches ? "instant" : "smooth");
        schedule();
      };

      showcase.querySelectorAll(".showcase-btn").forEach((btn) => {
        btn.hidden = false;
        btn.addEventListener("click", () => go(Number(btn.dataset.step)));
      });
      // Follow swipes and trackpad scrolling.
      ["pointerdown", "touchstart", "wheel", "keydown"].forEach((type) => {
        track.addEventListener(type, () => { target = null; }, { passive: true });
      });
      const settle = () => {
        const pos = position();
        // Leaving a copy also ends a scroll, just as the next one starts.
        if (target !== null && pos !== target) return;
        target = null;
        select((pos - 1 + slides.length) % slides.length);
        leaveCopy();
        schedule();
      };
      if ("onscrollend" in track) {
        track.addEventListener("scrollend", settle);
      } else {
        track.addEventListener("scroll", () => {
          clearTimeout(settleTimer);
          settleTimer = setTimeout(settle, 150);
        }, { passive: true });
      }
      showcase.addEventListener("pointerleave", schedule);
      showcase.addEventListener("focusout", schedule);
      document.addEventListener("visibilitychange", schedule);
      select(0);
      scrollToPosition(1, "instant");
      new ResizeObserver(fitHeight).observe(slides[0]);
      schedule();
    }

    // Mobile sidebar drawer
    const menuBtn = document.getElementById("menu-toggle");
    const sidebar = document.querySelector(".sidebar");
    if (menuBtn && sidebar) {
      menuBtn.addEventListener("click", () => {
        sidebar.classList.toggle("open");
      });
      sidebar.querySelectorAll("a").forEach((a) => {
        a.addEventListener("click", () => sidebar.classList.remove("open"));
      });
    }

    // Build On-this-page TOC + anchor links
    const main = document.querySelector(".doc-main");
    const tocList = document.getElementById("toc-list");
    if (main) {
      const headings = Array.from(main.querySelectorAll("h2[id], h3[id]"));
      headings.forEach((h) => {
        if (!h.querySelector(".anchor-link")) {
          const a = document.createElement("a");
          a.className = "anchor-link";
          a.href = `#${h.id}`;
          a.textContent = "#";
          a.setAttribute("aria-label", `Link to ${h.textContent}`);
          h.appendChild(a);
        }
        if (tocList && !h.classList.contains("api-symbol")) {
          const li = document.createElement("li");
          const link = document.createElement("a");
          link.href = `#${h.id}`;
          link.className = h.tagName === "H3" ? "toc-h3" : "";
          link.textContent = h.textContent.replace(/#$/, "").trim();
          li.appendChild(link);
          tocList.appendChild(li);
        }
      });

      const navigationHeadings = headings.filter((h) => !h.classList.contains("api-symbol"));
      if (navigationHeadings.length > 0) {
        const tocLinks = tocList ? Array.from(tocList.querySelectorAll("a")) : [];
        const sidebarLinks = sidebar ? Array.from(sidebar.querySelectorAll("a[href^='#']")) : [];
        const header = document.querySelector(".site-header");
        const updateActive = () => {
          let currentId = navigationHeadings[0].id;
          const threshold = header.offsetHeight + 50;
          for (const h of navigationHeadings) {
            if (h.getBoundingClientRect().top <= threshold) {
              currentId = h.id;
            }
          }
          tocLinks.forEach((a) => {
            a.classList.toggle("active", a.getAttribute("href") === `#${currentId}`);
          });
          sidebarLinks.forEach((a) => {
            a.classList.toggle("active", a.getAttribute("href") === `#${currentId}`);
          });
        };
        window.addEventListener("scroll", updateActive, { passive: true });
        updateActive();
      }
    }

    // Search modal
    const searchDialog = document.getElementById("search-dialog");
    const searchInput = document.getElementById("search-input");
    const searchResults = document.getElementById("search-results");
    const searchTrigger = document.getElementById("search-trigger");
    const searchClose = document.getElementById("search-close");

    function renderResults(query) {
      const q = query.trim().toLowerCase();
      const matches = q
        ? SEARCH_INDEX.filter((item) =>
            item.title.toLowerCase().includes(q) ||
            item.desc.toLowerCase().includes(q) ||
            item.page.toLowerCase().includes(q)
          ).slice(0, 30)
        : SEARCH_INDEX.slice(0, 8);
      if (matches.length === 0) {
        searchResults.innerHTML = `<div class="search-empty">No matching topics for "${escapeHtml(query)}"</div>`;
        return;
      }
      searchResults.innerHTML = matches.map((m, idx) => `
        <a class="search-result ${idx === 0 ? "selected" : ""}" href="${new URL(m.url, siteRoot).href}">
          <div class="search-result-top">
            <span>${escapeHtml(m.title)}</span>
            <span class="search-result-page">${escapeHtml(m.page)}</span>
          </div>
          <div class="search-result-desc">${escapeHtml(m.desc)}</div>
        </a>
      `).join("");
    }

    function fitSearchToViewport() {
      if (searchDialog.open && window.visualViewport) {
        searchDialog.style.setProperty("--search-viewport-height", `${window.visualViewport.height}px`);
      }
    }

    function openSearch() {
      if (searchDialog.open) return;
      searchInput.value = "";
      renderResults("");
      searchDialog.showModal();
      fitSearchToViewport();
    }

    searchTrigger.addEventListener("click", openSearch);
    searchClose.addEventListener("click", () => searchDialog.close());
    searchDialog.addEventListener("click", (e) => {
      if (e.target === searchDialog) searchDialog.close();
    });
    searchResults.addEventListener("click", (e) => {
      if (e.target.closest(".search-result")) searchDialog.close();
    });
    searchInput.addEventListener("input", () => renderResults(searchInput.value));
    searchInput.addEventListener("keydown", (e) => {
      if (e.key === "Enter") searchResults.querySelector(".search-result.selected")?.click();
    });
    window.visualViewport?.addEventListener("resize", fitSearchToViewport);
    document.addEventListener("keydown", (e) => {
      if ((e.key === "k" && (e.metaKey || e.ctrlKey)) || (e.key === "/" && !/INPUT|TEXTAREA/.test(document.activeElement?.tagName || ""))) {
        e.preventDefault();
        openSearch();
      }
    });
  });
})();
