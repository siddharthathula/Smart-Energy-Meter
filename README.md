# ⚡ My Custom ESP32 Smart Energy Meter

Hey! Thanks for checking out my Smart Energy Meter project. I built this because I was tired of commercial energy monitors that cost a fortune, lock my data in their proprietary clouds, and don't natively understand the progressive slab billing systems we have here (like TSSPDCL in India). 

I wanted something I truly owned. Something that could accurately track my heavy loads, alert me *before* I get a massive electricity bill, and serve a stunning, fast UI right on my local network without relying on slow cloud servers.

Here is exactly how I built it, how it works, and how you can replicate it!

## 🌟 Why I Built This
1. **No Cloud Lock-in**: All the data processing happens locally on the ESP32. 
2. **Slab Billing Awareness**: Regular meters just tell you kWh. Mine natively understands progressive pricing (e.g., 0-50 units are cheap, 500+ units are expensive) and gives me my *true* rolling cost in real-time.
3. **Instant Alerts**: By integrating Telegram, my meter securely pings my phone if my AC draws too much current, or if I hit my preset budget limit for the month. 

## ✨ What Makes It Special (The Novelty)
- **Embedded Web Dashboard**: I managed to pack an incredibly smooth, 60fps dark-themed web dashboard layout right into the ESP32's flash. You don't need a Raspberry Pi or a backend server to view your stats. Just go to its IP address!
- **Real-Time WebSockets**: The dashboard doesn't need refreshing. It actively listens to a WebSocket stream, updating voltage, current, power, and cost in real-time.
- **Hybrid Networking**: It connects to my home WiFi to send me Telegram messages, but it also creates its own Access Point (`SmartMeter`) as a fallback so I can always connect to it directly.

## 🏗️ How It Actually Works
### 1. The Hardware Side
I'm using an **ESP32** as the brain because it has dual ADC channels and runs web servers effortlessly.
- **Voltage**: I use a **ZMPT101B module** plugged into `GPIO 35`. It safely steps down the 230V AC grid voltage so the ESP32 can read the sine wave.
- **Current**: I use a non-invasive **SCT-013 clamp** around my main live wire, plugged into `GPIO 34`. 
- **Display**: An **I2C 16x2 LCD** is hooked up to the default I2C pins (`GPIO 21` for SDA, `GPIO 22` for SCL). It cycles through diagnostic pages every few seconds.

### 2. The Software Stack
- **EmonLib**: The library that samples the voltage and current thousands of times a second to calculate the true Root Mean Square (RMS) and Apparent Power.
- **ESPAsyncWebServer & ArduinoJson**: Serves the massive HTML/JS/CSS string representing the dashboard without pausing the energy calculations in the background.
- **Telegram Polling**: Instead of messing with complex webhooks and router port-forwarding, the ESP32 just securely polls the Telegram API for commands like `/status` and replies instantly.

## 🎯 How I Use It
- I clamped it around the main wire going into my distribution board so it reads the whole house.
- Whenever I hear the AC turn on, I can check the dashboard to see exactly how many Watts it is pulling.
- If my bill reaches Rs 500 midway through the month, my Telegram bot messages me and says "Cost Limit Reached!" so I know to be careful with my usage.

## 🛠️ How You Can Build It
### Step 1: The Code Configuration
1. Grab a copy of the `secrets.h` file and put your own WiFi and Telegram Bot credentials inside. **Do not** upload your real passwords to GitHub!
   ```cpp
   // secrets.h
   #ifndef SECRETS_H
   #define SECRETS_H

   #define HOME_SSID   "YOUR_WIFI_SSID"
   #define HOME_PASS   "YOUR_WIFI_PASSWORD"
   #define TG_TOKEN    "YOUR_TELEGRAM_BOT_TOKEN"
   #define TG_CHAT_ID  "YOUR_TELEGRAM_CHAT_ID"

   #endif
   ```
2. Open `Smart-Energy-Meter.ino` and look for the calibration lines. 
   ```cpp
   #define V_CAL       83.3f
   #define I_CAL       0.50f
   ```
   You will likely need to tweak these slightly using a multimeter to get perfectly accurate readings for your specific sensors.

### Step 2: Libraries Needed
Make sure you have these installed in your Arduino IDE:
- `EmonLib`
- `ESPAsyncWebServer`
- `AsyncTCP`
- `ArduinoJson`
- `LiquidCrystal_I2C`

### Step 3: Flash and Play
1. Flash the ESP32.
2. The LCD will boot up and try to connect to your WiFi.
3. Open Telegram, message your bot `/start`, and you should get a response!
4. Jump on your computer, type in the IP address shown on the LCD, and watch your live energy dashboard light up.

Feel free to fork this, submit PRs, or adapt the billing slabs to your own country's tiered system!
