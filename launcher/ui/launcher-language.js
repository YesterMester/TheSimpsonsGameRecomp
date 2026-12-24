(() => {
  const select = document.getElementById("s-ui_language");
  if (!select) return;

  const android = typeof window.AndroidLauncher !== "undefined";
  const language = android
      ? AndroidLauncher.language()
      : (document.documentElement.lang === "es" ? "es" : "en");

  select.value = language;
  const option = select.options[select.selectedIndex];
  const trigger = select.closest(".customselect")?.querySelector(".customselect-trigger .label");
  if (trigger && option) trigger.textContent = option.textContent;

  select.addEventListener("change", async () => {
    const next = select.value;
    if (!["en", "es"].includes(next)) return;

    let result;
    try {
      if (android) {
        result = JSON.parse(AndroidLauncher.request(
            "POST", "/api/ui-language", JSON.stringify({language: next})));
      } else {
        result = await fetch("/api/ui-language", {
          method: "POST",
          headers: {"X-Token": "__TOKEN__", "Content-Type": "application/json"},
          body: JSON.stringify({language: next}),
        }).then(response => response.json());
      }
      if (result.ok) location.href = next === "es" ? "/index-es.html" : "/index.html";
    } catch (_) {
      select.value = language;
    }
  });
})();
