// WebSocket connection
const ws = new WebSocket(`ws://${window.location.hostname}/ws`);

ws.onopen = () => console.log("✅ WebSocket connected");
ws.onmessage = (event) => {
    try {
        const data = JSON.parse(event.data);
        updateDashboard(data);
    } catch(e) {
        console.error("WS Parse Error", e);
    }
};
ws.onerror = (err) => console.error("WebSocket error:", err);

function sendCommand(cmd) {
  console.log("Attempting to send command:", cmd); 

  if (safetyLocked && cmd !== "stop" && cmd !== "reset") {
    console.warn("❌ Blocked command due to safety lockout.");
    return;
  }

  if (ws.readyState === WebSocket.OPEN) {
    const payload = JSON.stringify({ command: cmd });
    ws.send(payload);
    console.log("✅ Sent:", payload); 
  } else {
    console.error("⚠️ WebSocket not open. State:", ws.readyState);
  }
}

Chart.defaults.color = '#94a3b8'; 
Chart.defaults.borderColor = '#334155'; 

function createChart(ctx, label, color) {
  const gradient = ctx.getContext('2d').createLinearGradient(0, 0, 0, 400);
  gradient.addColorStop(0, color.replace('1)', '0.5)')); 
  gradient.addColorStop(1, 'rgba(0,0,0,0)');

  return new Chart(ctx, {
    type: "line",
    data: { 
      labels: [], 
      datasets: [{ 
        label, data: [], borderColor: color, backgroundColor: color, 
        borderWidth: 2, pointRadius: 0, pointHoverRadius: 4, tension: 0.4, fill: false 
      }] 
    },
    options: { 
      responsive: true, maintainAspectRatio: false,
      plugins: { legend: { display: false } },
      scales: { x: { grid: { display: false } }, y: { beginAtZero: true, grid: { color: '#334155' } } } 
    }
  });
}

const charts = {
  inclination: createChart(document.getElementById("inclinationChart"), "Inclination", "#3b82f6"),
  speed: createChart(document.getElementById("speedChart"), "Speed", "#10b981"),
  weight: createChart(document.getElementById("weightChart"), "Weight", "#f59e0b"),
  right_motor_temp: createChart(document.getElementById("rightMotorTempChart"), "Right Motor Temp", "#ef4444"),
  left_motor_temp: createChart(document.getElementById("leftMotorTempChart"), "Left Motor Temp", "#f43f5e"),
};

const batteryCtx = document.getElementById("batteryChart").getContext("2d");
const batteryChart = new Chart(batteryCtx, {
  type: "doughnut",
  data: {
    labels: ["Battery", "Empty"],
    datasets: [{
      data: [0, 100], backgroundColor: ["#10b981", "#334155"], borderWidth: 0, borderRadius: 20 
    }]
  },
  options: {
    circumference: 260, rotation: -130, cutout: "85%", 
    responsive: true, maintainAspectRatio: false,
    plugins: { legend: { display: false }, tooltip: { enabled: false } }
  }
});

let safetyLocked = false;
// NEW FLAG: Tracks if the user has dismissed the current fault
let isAcknowledged = false; 

function updateButtonState() {
  const up = document.querySelector("button.btn-up");
  const down = document.querySelector("button.btn-down");
  
  if (up && down) { 
      if (safetyLocked) {
        up.classList.add("disabled");
        down.classList.add("disabled");
      } else {
        up.classList.remove("disabled");
        down.classList.remove("disabled");
      }
  }
}

function updateSystemState(stateStr) {
  const badge = document.getElementById("systemStateBadge");
  if (!badge) return;

  badge.className = "state-badge"; 
  badge.innerText = stateStr;

  switch(stateStr) {
    case "LIFTING": badge.classList.add("state-lifting"); break;
    case "COOLING": badge.classList.add("state-cooling"); break;
    case "FAULT": badge.classList.add("state-fault"); break;
    default: badge.classList.add("state-idle"); break;
  }
}

function updateSafety(data) {
  let msg = "";
  
  if (data.state === "FAULT") {
      msg = "System Fault Detected (Check Logs)";
  } else {
      if (data.inclination > 60 || data.inclination < -60) msg = "Inclination Limit Reached";
      if (data.weight > 75) msg = "Overweight Limit";
      if (data.right_motor_temp > 65 || data.left_motor_temp > 65) msg = "Critical Temperature";
  }

  const modal = document.getElementById("safetyModal");
  const msgElem = document.getElementById("modalMessage");

  if (msg !== "") {
    // A fault exists
    safetyLocked = true;
    
    // Only show modal if user hasn't acknowledged THIS fault session yet
    if (!isAcknowledged) {
        if(msgElem) msgElem.innerText = msg;
        if(modal) modal.classList.remove("hidden");
    }
  } else {
    // No fault exists - System is safe
    if (data.state !== "FAULT" && data.state !== "COOLING") {
        safetyLocked = false;
        
        // Reset acknowledgment flag so the modal will show again for NEW faults
        isAcknowledged = false; 
        
        if(modal) modal.classList.add("hidden");
    }
  }
  updateButtonState();
}

function acknowledgeSafety() {
  // Set flag to prevent re-opening immediately
  isAcknowledged = true;
  document.getElementById("safetyModal").classList.add("hidden");
  
  // Try to reset system state (if fault condition is cleared physically)
  sendCommand('reset'); 
}

function toggleMaintModal() {
    const m = document.getElementById("maintModal");
    m.classList.toggle("hidden");
    if(!m.classList.contains("hidden")) fetchFaultLogs();
}

function switchTab(tab) {
    document.querySelectorAll(".tab-btn").forEach(b => b.classList.remove("active"));
    document.querySelectorAll(".tab-content").forEach(c => c.classList.remove("active"));
    
    const btn = document.querySelector(`button[onclick="switchTab('${tab}')"]`);
    if(btn) btn.classList.add("active");
    
    const content = document.getElementById(`tab-${tab}`);
    if(content) content.classList.add("active");
    
    if(tab === 'logs') fetchFaultLogs();
}

async function performTare() {
    if(!confirm("Is the lift empty and ready to zero?")) return;
    try {
        await fetch("/api/calibrate/tare", { method: "POST" });
        alert("Scale Zeroed Successfully");
    } catch(e) { alert("Error connecting to ESP32"); }
}

async function performCalibration() {
    const w = document.getElementById("knownWeight").value;
    if(!w || w <= 0) { alert("Please enter a valid weight"); return; }
    try {
        const formData = new FormData();
        formData.append("weight", w);
        const res = await fetch("/api/calibrate/set", { method: "POST", body: formData });
        if(res.ok) alert("Calibration Successful!");
        else alert("Calibration Failed");
    } catch(e) { alert("Connection Error"); }
}

async function fetchFaultLogs() {
    const list = document.getElementById("faultList");
    list.innerHTML = "<li>Loading...</li>";
    try {
        const res = await fetch("/api/faults");
        const logs = await res.json();
        list.innerHTML = "";
        if(logs.length === 0) list.innerHTML = "<li>No faults recorded.</li>";
        else {
            logs.forEach(log => {
                const li = document.createElement("li");
                li.innerText = log;
                list.appendChild(li);
            });
        }
    } catch(e) { list.innerHTML = "<li>Error loading logs</li>"; }
}

async function clearLogs() {
    if(!confirm("Delete all fault history?")) return;
    await fetch("/api/faults/clear", { method: "POST" });
    fetchFaultLogs();
}

function updateDashboard(data) {
    const timestamp = new Date().toLocaleTimeString();

    updateSafety(data);
    if(data.state) updateSystemState(data.state);

    for (const key in charts) {
      if (data[key] !== undefined) {
        charts[key].data.labels.push(timestamp);
        charts[key].data.datasets[0].data.push(data[key]);

        if (charts[key].data.labels.length > 10) {
          charts[key].data.labels.shift();
          charts[key].data.datasets[0].data.shift();
        }
        charts[key].update("none");
      }
    }

    if (data.battery !== undefined) {
      batteryChart.data.datasets[0].data[0] = data.battery;
      batteryChart.data.datasets[0].data[1] = 100 - data.battery;
      
      if(data.battery < 20) batteryChart.data.datasets[0].backgroundColor = ["#ef4444", "#334155"]; 
      else batteryChart.data.datasets[0].backgroundColor = ["#10b981", "#334155"];
      
      batteryChart.update();
      
      const battElem = document.getElementById("batteryPercent");
      if(battElem) battElem.innerHTML = `${data.battery.toFixed(1)}%`;
    }
}

async function fetchSensorData() {
  try {
    const res = await fetch("/api/sensors");
    const data = await res.json();
    updateDashboard(data);
  } catch (err) {
    console.error("Error fetching sensor data:", err);
  }
}

setInterval(fetchSensorData, 2000);


