// Applies the theme chosen in Settings. Loaded from <head>, before the page is
// drawn, so a Simple start never flashes the Modern look first.
'use strict';

function applyTheme(theme) {
  document.documentElement.classList.toggle('theme-simple', theme === 'simple');
}

try {
  // Same key as SETTINGS_KEY in app.js, which loads later.
  applyTheme((JSON.parse(localStorage.getItem('vitool.settings.v1')) || {}).theme);
} catch {
  // Unreadable settings: keep the default (Modern) theme.
}
