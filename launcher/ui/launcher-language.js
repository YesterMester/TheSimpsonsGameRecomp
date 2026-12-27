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

    try {
      const result = await api.post("/api/ui-language", {language: next});
      if (result.ok) location.href = next === "es" ? "/index-es.html" : "/index.html";
    } catch (_) {
      select.value = language;
    }
  });
})();
