// language.js - Language management for the AquaSensys
let currentLanguage = 'en';

// Initialize language on page load
document.addEventListener('DOMContentLoaded', () => {
  initializeLanguage();
});

function initializeLanguage() {
  // Try to load language from localStorage
  const savedLanguage = localStorage.getItem('aquasensys_language');
  if (savedLanguage && ['en', 'pt'].includes(savedLanguage)) {
    currentLanguage = savedLanguage;
  } else {
    // Default to browser language if possible, otherwise fallback to English
    const browserLang = navigator.language || navigator.userLanguage;
    if (browserLang.startsWith('pt')) {
      currentLanguage = 'pt';
    } else {
      currentLanguage = 'en';
    }
    
    // Save the default language
    localStorage.setItem('aquasensys_language', currentLanguage);
  }
  
  // Initialize the language selector
  const languageSelector = document.getElementById('languageSelector');
  if (languageSelector) {
    languageSelector.value = currentLanguage;
  }
  
  // Apply translations to the page
  applyTranslations();
}

function changeLanguage(lang) {
  if (['en', 'pt'].includes(lang)) {
    currentLanguage = lang;
    localStorage.setItem('aquasensys_language', lang);
    applyTranslations();
  }
}

function applyTranslations() {
  const elements = document.querySelectorAll('[data-i18n]');
  
  // Update the document title based on the current page
  if (window.location.pathname.includes('settings.html')) {
    document.title = translations[currentLanguage].settingsTitle;
  } else if (window.location.pathname.includes('diagnostics.html')) {
    document.title = 'AquaSensys - ' + translations[currentLanguage].diagnostics;
  } else {
    document.title = translations[currentLanguage].mainTitle;
  }
  
  // Update all elements with data-i18n attribute
  elements.forEach(element => {
    const key = element.getAttribute('data-i18n');
    if (translations[currentLanguage][key]) {
      if (element.tagName === 'INPUT' && element.type === 'placeholder') {
        element.placeholder = translations[currentLanguage][key];
      } else {
        element.textContent = fillUnits(translations[currentLanguage][key]);
      }
    }
  });

  // Unit labels ("bar"/"psi", "L/min"/"gal/min") outside translated text
  document.querySelectorAll('[data-unit]').forEach(element => {
    element.textContent = unitLabel(element.getAttribute('data-unit'));
  });
  
  // Special cases for certain elements
  const ipAddressElement = document.getElementById('ipAddress');
  if (ipAddressElement && ipAddressElement.textContent === 'Connecting...') {
    ipAddressElement.textContent = translations[currentLanguage].connecting;
  }
  
  // Update placeholder for inputs
  const placeholderElements = document.querySelectorAll('[data-i18n-placeholder]');
  placeholderElements.forEach(element => {
    const key = element.getAttribute('data-i18n-placeholder');
    if (translations[currentLanguage][key]) {
      element.placeholder = translations[currentLanguage][key];
    }
  });
  
  // Update main switch button text if present
  const mainSwitchBtnText = document.getElementById('mainSwitchBtnText');
  if (mainSwitchBtnText) {
    const switchState = document.getElementById('mainSwitch');
    if (switchState && switchState.dataset.status === 'ON') {
      mainSwitchBtnText.textContent = translations[currentLanguage].turnOff;
    } else {
      mainSwitchBtnText.textContent = translations[currentLanguage].turnOn;
    }
  }
  
  // Update labels inside small tags
  const smallElements = document.querySelectorAll('small[data-i18n]');
  smallElements.forEach(element => {
    const key = element.getAttribute('data-i18n');
    if (translations[currentLanguage][key]) {
      element.textContent = fillUnits(translations[currentLanguage][key]);
    }
  });

  // Update accessible names (icon-only buttons, regions)
  document.querySelectorAll('[data-i18n-aria]').forEach(element => {
    const key = element.getAttribute('data-i18n-aria');
    if (translations[currentLanguage][key]) {
      element.setAttribute('aria-label', translations[currentLanguage][key]);
    }
  });

  document.documentElement.lang = currentLanguage;

  // Let pages re-render text they build from live data (device name, pump
  // state, filter status), which data-i18n alone cannot resolve
  document.dispatchEvent(new Event('languagechanged'));
}

// Function to get translated text by key, with {p}/{f} unit tokens filled in
function i18n(key) {
  return fillUnits(translations[currentLanguage][key] || key);
}

// ---- Display units -------------------------------------------------------
// The firmware works in bar and L/min; "units" in config.json only changes
// what the web UI shows. 'p' = pressure, 'f' = flow. The choice is cached in
// localStorage so a page draws in the right units before /api/config answers.
const UNIT_LABELS = {
  metric:   { p: 'bar', f: 'L/min' },
  imperial: { p: 'psi', f: 'gal/min' }
};
const PSI_PER_BAR = 14.5038;
const LITRES_PER_US_GALLON = 3.78541;
let currentUnits = localStorage.getItem('aquasensys_units') === 'imperial' ? 'imperial' : 'metric';

function unitLabel(kind) {
  return UNIT_LABELS[currentUnits][kind] || '';
}

function fillUnits(text) {
  return String(text).replace(/\{p\}/g, unitLabel('p')).replace(/\{f\}/g, unitLabel('f'));
}

// Metric value -> the value shown in the current units
function toDisplayUnits(kind, value) {
  if (typeof value !== 'number' || !Number.isFinite(value) || currentUnits === 'metric') return value;
  return kind === 'p' ? value * PSI_PER_BAR : value / LITRES_PER_US_GALLON;
}

// Value typed in the current units -> metric, for the firmware
function fromDisplayUnits(kind, value) {
  if (typeof value !== 'number' || !Number.isFinite(value) || currentUnits === 'metric') return value;
  return kind === 'p' ? value / PSI_PER_BAR : value * LITRES_PER_US_GALLON;
}

// psi numbers are ~15x bigger than bar ones: readings shown to 2 decimals in bar get 1 in psi
function unitDecimals(kind, metricDecimals) {
  return currentUnits === 'imperial' && kind === 'p' && metricDecimals > 1 ? metricDecimals - 1 : metricDecimals;
}

// Format a metric reading for display; '--' when there is no reading
function formatUnits(kind, value, metricDecimals) {
  if (typeof value !== 'number' || !Number.isFinite(value)) return '--';
  return toDisplayUnits(kind, value).toFixed(unitDecimals(kind, metricDecimals));
}

function setUnits(units) {
  const next = units === 'imperial' ? 'imperial' : 'metric';
  localStorage.setItem('aquasensys_units', next);
  if (next === currentUnits) return;
  currentUnits = next;
  applyTranslations();
}
