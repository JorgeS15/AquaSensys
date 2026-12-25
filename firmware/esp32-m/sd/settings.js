// Configuration form elements
const formElements = {
  wifiForm: document.getElementById('wifiForm'),
  mqttForm: document.getElementById('mqttForm'),
  deviceForm: document.getElementById('deviceForm'),
  paramsForm: document.getElementById('paramsForm'),
  sensorsForm: document.getElementById('sensorsForm'),
  motorForm: document.getElementById('motorForm'),
  
  // Status elements
  wifiStatus: document.getElementById('wifiStatus'),
  ipAddress: document.getElementById('ipAddress'),
  
  // Action buttons
  rebootBtn: document.getElementById('rebootBtn'),
  factoryResetBtn: document.getElementById('factoryResetBtn')
};

const MOTOR_NUMBERS = [
  'motor_rated_current', 'ramp_time_s', 'ramp_max_s', 'ramp_start_angle', 'ramp_current_limit',
  'overload_class_s', 'max_phase_imbalance_pct', 'voltage_min', 'voltage_max', 'voltage_gain', 'phase_shift_deg'
];
const MOTOR_FIELDS = [...MOTOR_NUMBERS, 'phase_order', 'current_sensor'];
const CHECKBOXES = ['filter_alarm_enabled', 'check_sensor_supply', 'auto_resume'];

let isConnected = false;
let eventSource;

function connectSSE() {
  if (eventSource) {
    eventSource.close();
  }

  eventSource = new EventSource('/events');
  
  eventSource.onopen = () => {
    console.log('SSE connection opened');
    isConnected = true;
    updateConnectionStatus(true);
    // Load configuration after connection is established
    loadConfiguration();
  };

  eventSource.onerror = (e) => {
    console.log('SSE error:', e);
    isConnected = false;
    updateConnectionStatus(false);
    
    // Close the connection before attempting to reconnect
    eventSource.close();
    setTimeout(connectSSE, 3000);
  };
}

function updateConnectionStatus(connected) {
  formElements.wifiStatus.classList.toggle('offline', !connected);
  formElements.wifiStatus.querySelector('i').className =
    connected ? 'fas fa-wifi' : 'fas fa-exclamation-circle';
  formElements.ipAddress.textContent = connected ? window.location.hostname : i18n('connecting');
}

function loadConfiguration() {
  // Fetch configuration from the server
  fetch('/api/config')
    .then(response => {
      if (!response.ok) {
        throw new Error(`Server returned ${response.status}: ${response.statusText}`);
      }
      return response.json();
    })
    .then(data => {
      // Fill in the form fields with the current configuration
      populateFormFields(data);
    })
    .catch(error => {
      console.error('Error loading configuration:', error);
      showNotification('loadConfigError', 'error');
    });
}

// Fields marked data-qty="p" (pressure) or "f" (flow) hold bar / L/min in the
// firmware and are shown in the chosen units. The metric value is kept on the
// field, so saving a field nobody touched sends it back exactly, without the
// rounding of a bar -> psi -> bar round trip.
function showQuantity(id, metric) {
  const input = document.getElementById(id);
  if (!input) return;
  if (!input.dataset.metricStep) input.dataset.metricStep = input.getAttribute('step') || 'any';
  const kind = input.dataset.qty;
  const decimals = currentUnits === 'imperial' ? 1 : Number(input.dataset.dec || 2);
  const shown = String(Number(toDisplayUnits(kind, Number(metric)).toFixed(decimals)));
  input.dataset.metric = metric;
  input.dataset.shown = shown;
  // A converted value rarely lands on the metric step, which the browser would reject
  input.setAttribute('step', currentUnits === 'imperial' ? 'any' : input.dataset.metricStep);
  input.value = shown;
}

// The metric value of a data-qty field: the stored one if untouched, else converted
function quantityValue(input) {
  if (input.value === input.dataset.shown && input.dataset.metric !== undefined) {
    return Number(input.dataset.metric);
  }
  const n = Number(input.value);
  if (input.value === '' || Number.isNaN(n)) return null;
  return fromDisplayUnits(input.dataset.qty, n);
}

// Switching units redraws every quantity field in the new units right away
function changeUnits(units) {
  const fields = Array.from(document.querySelectorAll('input[data-qty]'));
  const metric = fields.map(quantityValue);
  setUnits(units);
  fields.forEach((input, i) => {
    if (metric[i] !== null) showQuantity(input.id, metric[i]);
  });
}

function populateFormFields(config) {
  // Units first: the quantity fields below are drawn in them
  const units = config.units === 'imperial' ? 'imperial' : 'metric';
  document.getElementById('units').value = units;
  setUnits(units);

  // WiFi settings
  document.getElementById('wifi_ssid').value = config.wifi_ssid || '';
  // Password is not filled for security reasons
  
  // MQTT settings
  document.getElementById('mqtt_server').value = config.mqtt_server || '';
  document.getElementById('mqtt_port').value = config.mqtt_port || 1883;
  document.getElementById('mqtt_user').value = config.mqtt_user || '';
  // Password is not filled for security reasons
  
  // Device profile — defaults match the firmware: 3/4" connection, Controller unit
  document.getElementById('device_type').value = config.device_type === 'M' ? 'M' : 'C';
  document.getElementById('device_name').value = config.device_name || '';
  document.getElementById('device_id').value = config.device_id || '';
  // Show the default a blank field resolves to — it depends on the device type
  const isMonitor = config.device_type === 'M';
  document.getElementById('motorCard').classList.toggle('hidden', isMonitor);
  document.getElementById('device_name').placeholder = 'AquaSensys ' + (isMonitor ? 'M' : config.board || 'C');
  // The board says which one it is; until then every field shows, with the widest limits
  const c1 = config.board === 'C1';
  document.querySelectorAll('.c3-only').forEach(el => el.classList.toggle('hidden', c1));
  const rated = document.getElementById('motor_rated_current');
  rated.min = c1 ? 1 : 0.3;
  rated.max = config.board === 'C3' ? 5 : 16;
  document.getElementById('device_id').placeholder = isMonitor ? 'aquasensys-m' : 'aquasensys';
  document.getElementById('connection_size').value = config.connection_size === '1' ? '1' : '3/4';
  document.getElementById('flow_k_factor').value = config.flow_k_factor ?? 0;
  document.getElementById('flow_k_offset').value = config.flow_k_offset ?? 0;
  document.getElementById('flow_sensor').value = config.flow_sensor || 'yf_b';
  showQuantity('max_flow_lpm', config.max_flow_lpm ?? 150);

  // Motor. The firmware always sends these, so there are no defaults here.
  MOTOR_FIELDS.forEach(key => {
    if (config[key] !== undefined) {
      const v = config[key];
      document.getElementById(key).value = typeof v === 'number' ? Number(v.toFixed(3)) : v;
    }
  });
  CHECKBOXES.forEach(key => { document.getElementById(key).checked = config[key] === true; });

  // System parameters
  showQuantity('min_pressure', config.min_pressure || 2.5);
  showQuantity('max_pressure', config.max_pressure || 3.5);
  showQuantity('pressure_offset', config.pressure_offset || 0);
  document.getElementById('temp_offset').value = config.temp_offset || 0;
  document.getElementById('log_interval_minutes').value = config.log_interval_minutes ?? 5;
  document.getElementById('update_check_hours').value = config.update_check_hours ?? 12;

  // Pressure sensors and the clogged-filter alarm
  const dual = config.dual_pressure_sensors === true;
  document.querySelector(`input[name="dual_pressure_sensors"][value="${dual}"]`).checked = true;
  document.getElementById('pressure_sensor').value =
    config.pressure_sensor === 'seeed_12bar' ? 'seeed_12bar' : 'fafeicy_5bar';
  showQuantity('filter_dp_warning', config.filter_dp_warning ?? 0.5);
  showQuantity('filter_min_flow_lpm', config.filter_min_flow_lpm ?? 5);
  document.getElementById('filter_alarm_delay_s').value = config.filter_alarm_delay_s ?? 30;
  updateSensorFields();
}

// The alarm settings only apply with two sensors, its values only when it's on
function updateSensorFields() {
  const dual = document.querySelector('input[name="dual_pressure_sensors"]:checked').value === 'true';
  const alarmOn = document.getElementById('filter_alarm_enabled').checked;
  document.getElementById('filterAlarmGroup').classList.toggle('hidden', !dual);
  document.getElementById('filterAlarmFields').classList.toggle('hidden', !alarmOn);
}

function saveConfiguration(formId, event) {
  event.preventDefault();
  
  const form = document.getElementById(formId);
  const formData = new FormData(form);
  const data = {};
  
  // Fields the firmware parses as numbers; FormData would hand over strings
  const numericKeys = [
    'mqtt_port', 'min_pressure', 'max_pressure', 'pressure_offset', 'temp_offset',
    'flow_k_factor', 'flow_k_offset', 'max_flow_lpm',
    'filter_dp_warning', 'filter_min_flow_lpm', 'filter_alarm_delay_s',
    'log_interval_minutes', 'update_check_hours', ...MOTOR_NUMBERS
  ];

  // Convert FormData to a plain object
  for (const [key, value] of formData.entries()) {
    // Skip empty password fields
    if ((key === 'wifi_password' || key === 'mqtt_password') && value === '') {
      continue;
    }
    const qtyInput = form.querySelector(`input[name="${key}"][data-qty]`);
    if (qtyInput) {
      const metric = quantityValue(qtyInput);
      if (metric !== null) data[key] = metric;
      continue;
    }
    if (numericKeys.includes(key)) {
      const n = Number(value);
      if (value === '' || Number.isNaN(n)) continue;  // leave the stored value alone
      data[key] = n;
      continue;
    }
    if (key === 'dual_pressure_sensors') {
      data[key] = value === 'true';
      continue;
    }
    data[key] = value;
  }

  // An unticked checkbox is left out of FormData, so read it directly
  CHECKBOXES.forEach(key => {
    const box = form.querySelector('#' + key);
    if (box) data[key] = box.checked;
  });
  
  // Send configuration to the server
  fetch('/api/config', {
    method: 'POST',
    headers: {
      'Content-Type': 'application/json',
    },
    body: JSON.stringify(data)
  })
  .then(response => {
    return response.json().then(body => {
      if (!response.ok) throw new Error(body.error || response.statusText);
      return body;
    });
  })
  .then(result => {
    console.log('Configuration saved:', result);
    showNotification('configSaved', 'success');
    
    // Show specific messages based on what changed
    if (result.wifi_changed) {
      showNotification('wifiUpdated', 'info');
    }
    
    if (result.mqtt_changed) {
      showNotification('mqttUpdated', 'info');
    }

    if (result.device_type_changed) {
      showNotification('deviceTypeUpdated', 'info');
    }
    
    // Reload configuration to reflect any changes
    setTimeout(() => {
      loadConfiguration();
    }, 1000);
  })
  .catch(error => {
    console.error('Error saving configuration:', error);
    showNotification('saveConfigError', 'error', error.message);
  });
}

function factoryReset() {
  if (confirm(i18n('factoryResetConfirm'))) {
    fetch('/api/factory-reset', {
      method: 'POST'
    })
    .then(response => {
      if (!response.ok) {
        throw new Error(`Server returned ${response.status}: ${response.statusText}`);
      }
      return response.json();
    })
    .then(data => {
      showNotification('factoryResetSuccess', 'success');
      setTimeout(() => {
        window.location.reload();
      }, 5000);
    })
    .catch(error => {
      console.error('Error performing factory reset:', error);
      showNotification('factoryResetError', 'error');
    });
  }
}

function rebootDevice() {
  if (confirm(i18n('rebootConfirm'))) {
    fetch('/reboot', {
      method: 'POST'
    })
    .then(response => {
      if (!response.ok) {
        throw new Error(`Server returned ${response.status}: ${response.statusText}`);
      }
      return response.json();
    })
    .then(data => {
      showNotification('rebootMessage', 'info');
      setTimeout(() => {
        checkConnection();
      }, 5000);
    })
    .catch(error => {
      console.error('Error rebooting device:', error);
      showNotification('rebootError', 'error');
    });
  }
}

function checkConnection() {
  const checkInterval = setInterval(() => {
    fetch('/', { method: 'HEAD' })
      .then(() => {
        clearInterval(checkInterval);
        showNotification('deviceOnline', 'success');
        setTimeout(() => {
          window.location.reload();
        }, 1000);
      })
      .catch(() => {
        console.log('Device still rebooting...');
      });
  }, 2000);
}

function showNotification(messageKey, type = 'info', detail = '') {
  // Get translated message or use the key as a fallback
  const message = translations[currentLanguage][messageKey] || messageKey;
  
  // Check if notification container exists, if not create it
  let container = document.getElementById('notification-container');
  if (!container) {
    container = document.createElement('div');
    container.id = 'notification-container';
    container.style.position = 'fixed';
    container.style.top = '20px';
    container.style.right = '20px';
    container.style.zIndex = '1000';
    document.body.appendChild(container);
  }
  
  // Create notification element
  const notification = document.createElement('div');
  notification.className = `notification ${type}`;
  notification.style.opacity = '0';
  notification.style.transform = 'translateX(50px)';
  
  notification.textContent = detail ? message + ': ' + detail : message;
  
  // Add close button
  const closeBtn = document.createElement('span');
  closeBtn.innerHTML = '&times;';
  closeBtn.style.position = 'absolute';
  closeBtn.style.right = '14px';
  closeBtn.style.top = '10px';
  closeBtn.style.fontSize = '1.3rem';
  closeBtn.style.cursor = 'pointer';
  closeBtn.onclick = function() {
    notification.style.opacity = '0';
    notification.style.transform = 'translateX(50px)';
    setTimeout(() => {
      container.removeChild(notification);
    }, 300);
  };
  notification.appendChild(closeBtn);
  
  // Add to container
  container.appendChild(notification);
  
  // Show with animation
  setTimeout(() => {
    notification.style.opacity = '1';
    notification.style.transform = 'translateX(0)';
  }, 10);
  
  // Auto-close after 5 seconds
  setTimeout(() => {
    if (notification.parentNode) {
      notification.style.opacity = '0';
      notification.style.transform = 'translateX(50px)';
      setTimeout(() => {
        if (notification.parentNode) {
          container.removeChild(notification);
        }
      }, 300);
    }
  }, 5000);
}

// Initialize when DOM is loaded
// Header shows which unit this is ("AquaSensys C1", "C3" or "M")
function loadDeviceName() {
  fetch('/api/device')
    .then(r => r.ok ? r.json() : null)
    .then(d => {
      const name = d && (d.display_name || d.name);
      if (name) document.getElementById('deviceName').textContent = name;
    })
    .catch(() => {});
}

document.addEventListener('DOMContentLoaded', () => {
  loadDeviceName();
  connectSSE();
  
  // Add event listeners for forms
  if (formElements.wifiForm) {
    formElements.wifiForm.addEventListener('submit', (e) => saveConfiguration('wifiForm', e));
  }
  
  if (formElements.mqttForm) {
    formElements.mqttForm.addEventListener('submit', (e) => saveConfiguration('mqttForm', e));
  }
  
  if (formElements.deviceForm) {
    formElements.deviceForm.addEventListener('submit', (e) => saveConfiguration('deviceForm', e));
  }

  if (formElements.paramsForm) {
    formElements.paramsForm.addEventListener('submit', (e) => saveConfiguration('paramsForm', e));
    document.getElementById('units').addEventListener('change', (e) => changeUnits(e.target.value));
  }

  if (formElements.motorForm) {
    formElements.motorForm.addEventListener('submit', (e) => saveConfiguration('motorForm', e));
  }

  if (formElements.sensorsForm) {
    formElements.sensorsForm.addEventListener('submit', (e) => saveConfiguration('sensorsForm', e));
    formElements.sensorsForm.querySelectorAll('input[name="dual_pressure_sensors"], #filter_alarm_enabled')
      .forEach(input => input.addEventListener('change', updateSensorFields));
  }
  
  // Add event listeners for action buttons
  if (formElements.rebootBtn) {
    formElements.rebootBtn.addEventListener('click', rebootDevice);
  }
  
  if (formElements.factoryResetBtn) {
    formElements.factoryResetBtn.addEventListener('click', factoryReset);
  }
  
  // Language selector event listener
  const languageSelector = document.getElementById('languageSelector');
  if (languageSelector) {
    languageSelector.addEventListener('change', (e) => {
      changeLanguage(e.target.value);
    });
  }
});