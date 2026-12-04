// Render ```mermaid blocks with a lazily loaded Mermaid build.
(function () {
  const blocks = Array.from(
    document.querySelectorAll("pre > code.language-mermaid")
  );
  if (blocks.length === 0) {
    return;
  }

  const script = document.createElement("script");
  script.src = "https://cdn.jsdelivr.net/npm/mermaid@12.4.1/dist/mermaid.min.js";
  script.onload = function () {
    for (const code of blocks) {
      const container = document.createElement("div");
      container.className = "mermaid";
      container.textContent = code.textContent;
      code.parentElement.replaceWith(container);
    }
    const dark = ["coal", "navy"].some((name) =>
      document.documentElement.classList.contains(name)
    );
    mermaid.initialize({
      startOnLoad: false,
      securityLevel: "strict",
      theme: dark ? "dark" : "default",
    });
    mermaid
      .run({ querySelector: ".mermaid", suppressErrors: true })
      .catch(function (error) {
        console.error("Mermaid:", error);
      });
  };
  script.onerror = function () {
    console.error("Failed to load Mermaid");
  };
  document.head.appendChild(script);
})();
