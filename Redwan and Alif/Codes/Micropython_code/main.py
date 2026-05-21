# main.py — PZEM-004T Energy Monitor (MicroPython)
# ============================================================
# Hardware: ESP32 + PZEM-004T v3.0 (UART)
# Features: AP + STA WiFi, Web Dashboard, CSV logging, Live calculations

import machine, time, network, socket, os, json, math
from machine import UART, Pin

# ── Configuration ────────────────────────────────────────────
WIFI_SSID     = "Abrar"
WIFI_PASS     = "@@@@@@@@"
AP_SSID       = "PZEM-Monitor"
AP_PASS       = "pzem1234"

CSV_FILE      = "/pzem_log.csv"
CSV_MAX_SIZE  = 400000  # 400KB cap, then rotate
READ_INTERVAL = 5000    # 5 seconds

# PZEM-004T v3.0 Modbus defaults
PZEM_ADDR     = 0xF8
PZEM_BAUD     = 9600

# ── PZEM-004T Modbus Reader ─────────────────────────────────
class PZEM004T:
    def __init__(self, uart_id=2, tx=12, rx=13, baud=9600):
        self.uart = UART(uart_id, baudrate=baud, tx=Pin(tx), rx=Pin(rx), timeout=100)
        time.sleep_ms(100)
    
    def _crc16(self, data):
        crc = 0xFFFF
        for byte in data:
            crc ^= byte
            for _ in range(8):
                if crc & 0x0001:
                    crc = (crc >> 1) ^ 0xA001
                else:
                    crc >>= 1
        return bytes([crc & 0xFF, crc >> 8])
    
    def _send_cmd(self, cmd, payload=b''):
        frame = bytes([PZEM_ADDR, cmd]) + payload
        frame += self._crc16(frame)
        self.uart.write(frame)
        time.sleep_ms(200)
        resp = self.uart.read()
        return resp
    
    def read_all(self):
        # Read input registers 0x0000 - 0x000A (10 registers = 20 bytes)
        resp = self._send_cmd(0x04, bytes([0x00, 0x00, 0x00, 0x0A]))
        if not resp or len(resp) < 25:
            return None
        
        # Verify CRC
        data, recv_crc = resp[:-2], resp[-2:]
        calc_crc = self._crc16(data)
        if recv_crc != calc_crc:
            return None
        
        # Parse registers (big-endian)
        def reg(offset):
            return (resp[3 + offset*2] << 8) | resp[4 + offset*2]
        
        voltage     = reg(0) / 10.0           # V
        current     = (reg(1) | (reg(2) << 16)) / 1000.0  # A (32-bit)
        power       = (reg(3) | (reg(4) << 16)) / 10.0    # W (32-bit)
        energy      = (reg(5) | (reg(6) << 16)) / 1000.0  # kWh (32-bit)
        frequency   = reg(7) / 10.0           # Hz
        pf          = reg(8) / 100.0          # Power Factor
        alarm       = reg(9)                  # Alarm status
        
        return {
            'voltage': voltage,
            'current': current,
            'power': power,
            'energy': energy,
            'frequency': frequency,
            'pf': pf,
            'alarm': alarm
        }

# ── Global State ─────────────────────────────────────────────
pzem = PZEM004T()
latest = {'voltage': 0, 'current': 0, 'power': 0, 'energy': 0, 
          'frequency': 0, 'pf': 0, 'valid': False, 'ts': 0}
record_count = 0
session_start = time.ticks_ms()

# ── Filesystem Helpers ───────────────────────────────────────
def init_csv():
    try:
        os.stat(CSV_FILE)
        print("[FS] Existing CSV found")
    except OSError:
        with open(CSV_FILE, 'w') as f:
            f.write("uptime_ms,voltage_V,current_A,power_W,energy_kWh,frequency_Hz,pf,va_kva,reactive_var,cost_usd\n")
        print("[FS] CSV created with header")

def append_csv(data):
    global record_count
    
    # Rotate if too large
    try:
        st = os.stat(CSV_FILE)
        if st[6] >= CSV_MAX_SIZE:  # st_size index
            os.remove(CSV_FILE)
            with open(CSV_FILE, 'w') as f:
                f.write("uptime_ms,voltage_V,current_A,power_W,energy_kWh,frequency_Hz,pf,va_kva,reactive_var,cost_usd\n")
            record_count = 0
            print("[FS] CSV rotated (size cap reached)")
    except OSError:
        pass
    
    # Calculated fields
    va = data['voltage'] * data['current'] / 1000.0  # kVA
    reactive = math.sqrt(max(0, va**2 - (data['power']/1000)**2)) * 1000  # VAR
    cost = data['energy'] * 0.15  # $0.15/kWh example rate
    
    row = "{},{:.1f},{:.3f},{:.1f},{:.3f},{:.1f},{:.2f},{:.3f},{:.1f},{:.4f}\n".format(
        data['ts'], data['voltage'], data['current'], data['power'],
        data['energy'], data['frequency'], data['pf'], va, reactive, cost
    )
    
    with open(CSV_FILE, 'a') as f:
        f.write(row)
    record_count += 1
    print("[CSV] Row #{} saved".format(record_count))

def get_fs_stats():
    try:
        st = os.statvfs('/')
        total = st[0] * st[2]  # f_frsize * f_blocks
        free = st[0] * st[3]   # f_frsize * f_bavail
        used = total - free
        return total, used, free
    except:
        return 1, 0, 1

# ── WiFi Setup ───────────────────────────────────────────────
def setup_wifi():
    wlan = network.WLAN(network.STA_IF)
    ap = network.WLAN(network.AP_IF)
    
    # Start AP
    ap.active(True)
    ap.config(essid=AP_SSID, password=AP_PASS, authmode=network.AUTH_WPA_WPA2_PSK)
    ap_ip = ap.ifconfig()[0]
    print("[WiFi] AP started: {} @ {}".format(AP_SSID, ap_ip))
    
    # Connect STA
    wlan.active(True)
    wlan.connect(WIFI_SSID, WIFI_PASS)
    
    t0 = time.ticks_ms()
    while not wlan.isconnected() and time.ticks_diff(time.ticks_ms(), t0) < 15000:
        time.sleep_ms(500)
    
    if wlan.isconnected():
        sta_ip = wlan.ifconfig()[0]
        print("[WiFi] STA connected: {}".format(sta_ip))
        return ap_ip, sta_ip, True
    else:
        print("[WiFi] STA failed, AP-only mode")
        retu