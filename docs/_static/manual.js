// The extension stretches every diagram to the width of the page. Give each one its
// own size; the style sheet still limits it to the page.
new MutationObserver(() => {
    for (const svg of document.querySelectorAll("pre.mermaid > svg[viewBox]")) {
        const width = svg.viewBox.baseVal.width + "px";
        if (svg.style.width !== width)
            svg.style.width = width;
    }
}).observe(document.documentElement, { childList: true, subtree: true });

// Options such as -a stay on one line. Long messages may break.
document.addEventListener("DOMContentLoaded", () => {
  for (const code of document.querySelectorAll("td code"))
    if (code.textContent.length < 24) code.classList.add("short");
});
