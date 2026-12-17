(() => {
  const root = document.documentElement;
  const savedTheme = localStorage.getItem("baf-theme");
  const systemDark = window.matchMedia && window.matchMedia("(prefers-color-scheme: dark)").matches;
  const initialTheme = savedTheme || (systemDark ? "dark" : "light");
  root.setAttribute("data-theme", initialTheme);

  const SEARCH_INDEX = [
    { title: "Quick Start & Installation", page: "Home", url: "./index.html#quick-start", desc: "Install the prebuilt Baf release on Linux x86-64 or ARM64." },
    { title: "Hello, Baf", page: "Guide", url: "./guide.html#hello-world", desc: "Create baf.toml and hello.baf, then run your first program." },
    { title: "CLI Commands", page: "Guide", url: "./guide.html#cli", desc: "baf build, baf run, baf test, baf bench, baf check, baf version, debug vs optimized profiles." },
    { title: "Packages & baf.toml", page: "Guide", url: "./guide.html#packages", desc: "Project manifests, package-private defaults, Git dependencies in .baf/deps/." },
    { title: "Types & Declarations", page: "Guide", url: "./guide.html#types", desc: "i8..i64, u8..u64, f32, f64, bool, str, any, slices, maps, structs, pointers." },
    { title: "Control Flow & switch", page: "Guide", url: "./guide.html#control-flow", desc: "if/else, for/range loops, non-fallthrough switch, tagless switch, defer." },
    { title: "Functions, Methods & Closures", page: "Guide", url: "./guide.html#functions", desc: "Explicit return types, void, multi-return tuples, receivers, arrow closures, bound methods." },
    { title: "Generics & Implicit Interfaces", page: "Guide", url: "./guide.html#generics", desc: "Monomorphized <T>, comparable constraint, implicit interfaces, Mapper<T>." },
    { title: "Error Handling: try, catch, or", page: "Guide", url: "./guide.html#errors", desc: "error interface, try propagation, catch blocks, or fallbacks for maps/ptrs/tuples." },
    { title: "Dynamic Values: any & unbox<T>", page: "Guide", url: "./guide.html#dynamic-any", desc: "Runtime type-safe boxing and unboxing with unbox<T>(val)." },
    { title: "Attributes & comptime", page: "Guide", url: "./guide.html#comptime", desc: "attr type structs, @Attr annotations, comptime if, comptime for fields_of<T>()." },
    { title: "Structured Concurrency (task)", page: "Guide", url: "./guide.html#concurrency", desc: "task.scope, task.with_timeout, task.supervise, task.shield, s.spawn, M:N netpoller." },
    { title: "Memory & Garbage Collection", page: "Guide", url: "./guide.html#gc", desc: "Precise shadow-stack mark-and-sweep GC, escape analysis, BafGcFrame." },
    { title: "Testing & Benchmarking", page: "Guide", url: "./guide.html#testing", desc: "xxx.test.baf files, testing.T, bench.B, baf test, baf bench." },
    { title: "fmt — Formatted I/O", page: "Stdlib", url: "./stdlib.html#fmt", desc: "print, println, compile-time checked printf and sprintf." },
    { title: "io — Streaming Interfaces", page: "Stdlib", url: "./stdlib.html#io", desc: "Reader, Writer, Closer, ReadWriter, eof, copy, read_all, read_full." },
    { title: "os — Files, Env & Processes", page: "Stdlib", url: "./stdlib.html#os", desc: "open, create, read_file, write_file, read_dir, getenv, args, exit." },
    { title: "strings & bytes", page: "Stdlib", url: "./stdlib.html#strings", desc: "strings.Builder, strings.Reader, bytes.Buffer, split, cut, trim, join." },
    { title: "strconv & math", page: "Stdlib", url: "./stdlib.html#strconv", desc: "itoa, atoi, parse_i64, parse_f64, format_f64, math.sqrt, pi, e." },
    { title: "slices — Generic Slice Helpers", page: "Stdlib", url: "./stdlib.html#slices", desc: "contains, clone, map, filter, in-place O(n log n) sort_func." },
    { title: "time & sync", page: "Stdlib", url: "./stdlib.html#time-sync", desc: "Duration, Time, Mutex, RWMutex, WaitGroup, Once, AtomicI64/U64/Bool." },
    { title: "task — Scoped Concurrency", page: "Stdlib", url: "./stdlib.html#task", desc: "Scope, scope, with_timeout, with_deadline, supervise, shield, sleep." },
    { title: "json — Marshal, Decode & Streaming", page: "Stdlib", url: "./stdlib.html#json", desc: "marshal, decode<T>, @json.Field attributes, Encoder/Decoder, Value." },
    { title: "net, net/http & net/url", page: "Stdlib", url: "./stdlib.html#net", desc: "TCP listen/dial, dial_tls, ServeMux, Server, Client, URL parsing." },
    { title: "crypto/rand, bufio, errors, sys", page: "Stdlib", url: "./stdlib.html#other", desc: "rand.fill, bufio.Reader/Writer, errors.new, sys syscalls, testing, bench." },
    { title: "Language Specification (v0.2)", page: "Spec", url: "./spec.html", desc: "Formal specification of Baf lexical rules, types, operators, runtime, and CLI." }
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
    "len", "cap", "new", "make", "append", "copy", "delete", "panic", "unbox",
    "fields_of", "elem_of", "key_of", "val_of", "is_same", "implements",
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

    document.querySelectorAll(".code-block").forEach((block) => {
      const btn = block.querySelector(".copy-btn");
      const code = block.querySelector("pre > code");
      if (!btn || !code) return;
      btn.addEventListener("click", async () => {
        try {
          await navigator.clipboard.writeText(code.textContent || "");
          btn.textContent = "Copied";
          setTimeout(() => { btn.textContent = "Copy"; }, 1400);
        } catch {
          btn.textContent = "Failed";
        }
      });
    });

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
        if (tocList) {
          const li = document.createElement("li");
          const link = document.createElement("a");
          link.href = `#${h.id}`;
          link.className = h.tagName === "H3" ? "toc-h3" : "";
          link.textContent = h.textContent.replace(/#$/, "").trim();
          li.appendChild(link);
          tocList.appendChild(li);
        }
      });

      if (tocList && headings.length > 0) {
        const tocLinks = Array.from(tocList.querySelectorAll("a"));
        const sidebarLinks = sidebar ? Array.from(sidebar.querySelectorAll("a[href^='#']")) : [];
        const updateActive = () => {
          let currentId = headings[0].id;
          const threshold = 110;
          for (const h of headings) {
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
    const backdrop = document.getElementById("search-backdrop");
    const searchInput = document.getElementById("search-input");
    const searchResults = document.getElementById("search-results");
    const searchTrigger = document.getElementById("search-trigger");

    function renderResults(query) {
      if (!searchResults) return;
      const q = query.trim().toLowerCase();
      const matches = q
        ? SEARCH_INDEX.filter((item) =>
            item.title.toLowerCase().includes(q) ||
            item.desc.toLowerCase().includes(q) ||
            item.page.toLowerCase().includes(q)
          )
        : SEARCH_INDEX.slice(0, 8);
      if (matches.length === 0) {
        searchResults.innerHTML = `<div class="search-empty">No matching topics for "${escapeHtml(query)}"</div>`;
        return;
      }
      searchResults.innerHTML = matches.map((m, idx) => `
        <a class="search-result ${idx === 0 ? "selected" : ""}" href="${m.url}">
          <div class="search-result-top">
            <span>${escapeHtml(m.title)}</span>
            <span class="search-result-page">${escapeHtml(m.page)}</span>
          </div>
          <div class="search-result-desc">${escapeHtml(m.desc)}</div>
        </a>
      `).join("");
    }

    function openSearch() {
      if (!backdrop || !searchInput) return;
      backdrop.classList.add("open");
      searchInput.value = "";
      renderResults("");
      setTimeout(() => searchInput.focus(), 10);
    }

    function closeSearch() {
      if (!backdrop) return;
      backdrop.classList.remove("open");
    }

    if (searchTrigger) searchTrigger.addEventListener("click", openSearch);
    if (backdrop) {
      backdrop.addEventListener("click", (e) => {
        if (e.target === backdrop) closeSearch();
      });
    }
    if (searchInput) {
      searchInput.addEventListener("input", () => renderResults(searchInput.value));
      searchInput.addEventListener("keydown", (e) => {
        if (e.key === "Escape") closeSearch();
        if (e.key === "Enter") {
          const sel = searchResults && searchResults.querySelector(".search-result.selected");
          if (sel) window.location.href = sel.getAttribute("href");
        }
      });
    }
    document.addEventListener("keydown", (e) => {
      if ((e.key === "k" && (e.metaKey || e.ctrlKey)) || (e.key === "/" && !/INPUT|TEXTAREA/.test(document.activeElement?.tagName || ""))) {
        e.preventDefault();
        openSearch();
      } else if (e.key === "Escape") {
        closeSearch();
      }
    });
  });
})();
