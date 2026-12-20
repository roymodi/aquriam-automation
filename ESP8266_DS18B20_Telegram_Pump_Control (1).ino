#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiUdp.h>
#include <ESP8266HTTPClient.h>
#include <NTPClient.h>
#include <Ticker.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <time.h>

#define LED_PIN 2
#define TEMP_SENSOR_PIN 14  // DS18B20 data pin: ESP8266 GPIO14 (D5)
#define PUMP_OUT_PIN 5
#define PUMP_IN_PIN 4
#define PUMP_ON HIGH
#define PUMP_OFF LOW

// WiFi / Telegram
const char* ssid = "gust";
const char* password = "Gust@1603";
const char* BOT_TOKEN = "8895705973:AAGh5nTz-oHpjIYPx4nv7lveNRmIdl8IoOM";
const char* CHAT_ID = "2033576688";

// Default clock used when NTP is unavailable
// Format: Weekday, YYYY-MM-DD HH:MM:SS
const char* DEFAULT_DATETIME="monday, 1900-01-1 00:00:00";

// Pump PWM
const int PUMP_START_DUTY=100;
const int PUMP_FULL_DUTY=1023;
const unsigned long SOFT_START_TIME=7000UL;

// Automatic water change
// Sunday and Thursday at 9:00 AM
// OUT 7 minutes -> WAIT 53 minutes -> IN 7 minutes
const unsigned long OUT_TIME=7UL*60UL*1000UL;
const unsigned long WAIT_TIME=53UL*60UL*1000UL;
//const unsigned long IN_TIME=7UL*60UL*1000UL;
const unsigned long IN_TIME = (7 * 60 + 30) * 1000UL; // 450 seconds * 1000

String g_timeStr;
String g_weekdayStr;
String g_monthStr;
float g_ntcTemperature=0.0;  // Default temperature when DS18B20 is missing
bool g_pumpOutActive=false;
bool g_pumpInActive=false;

// DS18B20 temperature sensor controller
OneWire oneWire(TEMP_SENSOR_PIN);
DallasTemperature ds18b20(&oneWire);

class DS18B20Controller{
private:
  float temperature=0.0;
  bool conversionPending=false;
  unsigned long conversionStart=0;
  unsigned long lastRequestTime=0;
  const unsigned long SAMPLE_INTERVAL=5000UL;
  const unsigned long CONVERSION_TIME=750UL;

public:
  void begin(){
    ds18b20.begin();
    ds18b20.setResolution(12);
    ds18b20.setWaitForConversion(false);
    ds18b20.requestTemperatures();
    conversionPending=true;
    conversionStart=millis();
    lastRequestTime=millis();
    temperature=0.0;
    Serial.println("DS18B20 temperature sensor ready (default: 0.0 C)");
  }

  void update(){
    unsigned long now=millis();

    if(conversionPending && now-conversionStart>=CONVERSION_TIME){
      float reading=ds18b20.getTempCByIndex(0);

      // A missing, disconnected, or invalid sensor uses the default 0.0 C.
      if(reading==DEVICE_DISCONNECTED_C || reading < -55.0 || reading > 125.0 || isnan(reading)){
        temperature=0.0;
        Serial.println("DS18B20 not detected; using default 0.0 C");
      }else{
        temperature=reading;
      }
      conversionPending=false;
    }

    if(!conversionPending && now-lastRequestTime>=SAMPLE_INTERVAL){
      ds18b20.requestTemperatures();
      conversionPending=true;
      conversionStart=now;
      lastRequestTime=now;
    }
  }

  float getTemperature(){return temperature;}
};
DS18B20Controller ntc;

// LED controller
class LedController{
private:
  bool blinking=false;
  unsigned long blinkStart=0;
  unsigned long blinkInterval=0;
  unsigned long blinkDuration=0;
public:
  void begin(){
    pinMode(LED_PIN,OUTPUT);
    digitalWrite(LED_PIN,HIGH);
  }
  void on(){
    blinking=false;
    digitalWrite(LED_PIN,LOW);
  }
  void off(){
    blinking=false;
    digitalWrite(LED_PIN,HIGH);
  }
  void blinkOnce(unsigned long intervalMs,unsigned long durationMs){
    blinking=true;
    blinkStart=millis();
    blinkInterval=intervalMs;
    blinkDuration=durationMs;
  }
  void update(){
    if(!blinking)return;
    unsigned long elapsed=millis()-blinkStart;
    if(elapsed>=blinkDuration){
      blinking=false;
      digitalWrite(LED_PIN,HIGH);
      return;
    }
    digitalWrite(LED_PIN,((elapsed/blinkInterval)%2==0)?LOW:HIGH);
  }
};
LedController led;

// Telegram command handler is implemented after WaterPumpController.
void handlePumpCommand(String command, String chatId);

// Telegram controller
class TelegramController{
private:
  String url;
  long updateOffset=0;
  unsigned long lastListenerCheck=0;
  const unsigned long LISTENER_INTERVAL=1000UL;

  String urlEncode(String text){
    String encoded="";
    const char* hex="0123456789ABCDEF";
    for(unsigned int i=0;i<text.length();i++){
      char c=text[i];
      if((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='-'||c=='_'||c=='.'){
        encoded+=c;
      }else if(c==' '){
        encoded+="+";
      }else{
        encoded+='%';
        encoded+=hex[(c>>4)&0x0F];
        encoded+=hex[c&0x0F];
      }
    }
    return encoded;
  }

  String readTelegram(String urlString){
    if(WiFi.status()!=WL_CONNECTED)return "";
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if(!http.begin(client,urlString))return "";
    int httpCode=http.GET();
    String response="";
    if(httpCode==200)response=http.getString();
    http.end();
    return response;
  }

  void sendMessageToChat(String chatId,String message){
    if(WiFi.status()!=WL_CONNECTED)return;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if(!http.begin(client,url))return;
    http.addHeader("Content-Type","application/x-www-form-urlencoded");
    String body="chat_id="+chatId;
    body+="&text="+urlEncode(message);
    int httpCode=http.POST(body);
    Serial.print("Telegram send HTTP code: ");
    Serial.println(httpCode);
    http.end();
  }

public:
  void sendStatus(String chatId){
    String message="ESP STATUS\n";
    message+="Time: "+g_timeStr+"\n";
    message+="Weekday: "+g_weekdayStr+"\n";
    message+="Month: "+g_monthStr+"\n";
    message+="Temperature: "+String(g_ntcTemperature,1)+" C\n";
    message+="GPIO OUT: ";
    message+=g_pumpOutActive?"ON\n":"OFF\n";
    message+="GPIO IN: ";
    message+=g_pumpInActive?"ON\n":"OFF\n";
    message+="WiFi: ";
    message+=(WiFi.status()==WL_CONNECTED)?"CONNECTED\n":"OFFLINE\n";
    message+="\nAVAILABLE COMMANDS\n";
    message+="pump out test - OUT pump for 5 minutes\n";
    message+="pump in test - IN pump for 5 minutes 30 seconds\n";
    message+="stop - Immediately stop both pumps\n";
    sendMessageToChat(chatId,message);
  }

public:
  void begin(){
    url="https://api.telegram.org/bot";
    url+=BOT_TOKEN;
    url+="/sendMessage";
    updateOffset=0;
    lastListenerCheck=millis();
    Serial.println("Telegram controller ready");
  }

  bool sendMessage(String message){
    if(WiFi.status()!=WL_CONNECTED){
      Serial.println("Telegram send failed: WiFi offline");
      return false;
    }
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    if(!http.begin(client,url)){
      Serial.println("Telegram HTTP begin failed");
      return false;
    }
    http.addHeader("Content-Type","application/x-www-form-urlencoded");
    String body="chat_id="+String(CHAT_ID);
    body+="&text="+urlEncode(message);
    int httpCode=http.POST(body);
    Serial.print("Telegram HTTP code: ");
    Serial.println(httpCode);
    http.end();
    return httpCode==200;
  }

  void systemStarted(){
    sendMessage("ESP8266 started\nTime: "+g_timeStr+"\nWeekday: "+g_weekdayStr+"\nMonth: "+g_monthStr);
  }

  void wifiConnected(){
    sendMessage("WiFi connected");
  }

  void firstTemperatureUpdate(float temperature){
    String message="WATER TEMPERATURE\n";
    message+="Temperature: "+String(temperature,1)+" C\n";
    message+="Time: "+g_timeStr;
    sendMessage(message);
  }

  void ntpSuccess(){
    sendMessage("NTP time update SUCCESS\nTime: "+g_timeStr+"\nWeekday: "+g_weekdayStr+"\nMonth: "+g_monthStr);
  }

  void ntpFailed(){
    sendMessage("NTP time update FAILED\nUsing default clock");
  }

  void temperatureUpdate(float temperature){
    String message="WATER TEMPERATURE\n";
    message+="Temperature: "+String(temperature,1)+" C\n";
    message+="Time: "+g_timeStr;
    sendMessage(message);
  }

  void waterChangeStarted(){
    sendMessage("WATER CHANGE STARTED\nTime: "+g_timeStr+"\nPump OUT ON - 7 minutes");
  }

  void pumpOutOff(){
    sendMessage("Pump OUT OFF\nWaiting 53 minutes...");
  }

  void pumpInOn(){
    sendMessage("53 minute wait finished\nPump IN ON - 7 minutes");
  }

  void waterChangeFinished(){
    sendMessage("WATER CHANGE FINISHED\nPump IN OFF\nTime: "+g_timeStr);
  }

  // Any Telegram message from CHAT_ID gets ESP status
  // Telegram listener
  void listenerUpdate(){
    if(WiFi.status()!=WL_CONNECTED)return;
    if(millis()-lastListenerCheck<LISTENER_INTERVAL)return;
    lastListenerCheck=millis();

    String requestUrl="https://api.telegram.org/bot";
    requestUrl+=BOT_TOKEN;
    requestUrl+="/getUpdates?offset=";
    requestUrl+=String(updateOffset);
    requestUrl+="&timeout=0";

    String response=readTelegram(requestUrl);
    if(response.length()==0)return;

    int resultPos=response.indexOf("\"result\":");
    if(resultPos<0)return;

    // No new Telegram messages
    if(response.indexOf("\"result\":[]")>=0)return;

    int searchPos=resultPos;

    while(true){
      int updatePos=response.indexOf("\"update_id\":",searchPos);
      if(updatePos<0)break;

      int updateStart=updatePos+12;
      int updateEnd=response.indexOf(",",updateStart);
      if(updateEnd<0)break;

      long updateId=response.substring(updateStart,updateEnd).toInt();

      // Move offset forward so this update is not processed again
      updateOffset=updateId+1;

      int chatIdPos=response.indexOf("\"chat\":{\"id\":",updatePos);
      int textPos=response.indexOf("\"text\":\"",updatePos);

      if(chatIdPos>=0&&textPos>=0){
        int chatStart=chatIdPos+13;
        int chatEnd=response.indexOf(",",chatStart);

        if(chatEnd<0)
          chatEnd=response.indexOf("}",chatStart);

        if(chatEnd>chatStart){
          String incomingChatId=response.substring(chatStart,chatEnd);

          int textStart=textPos+8;
          int textEnd=response.indexOf("\"",textStart);

          if(textEnd>textStart){
            String message=response.substring(textStart,textEnd);

            Serial.println("------------------------------");
            Serial.println("Telegram message received");
            Serial.print("Chat ID: ");
            Serial.println(incomingChatId);
            Serial.print("Message: ");
            Serial.println(message);
            Serial.print("Update ID: ");
            Serial.println(updateId);
            Serial.println("------------------------------");

            if(incomingChatId==String(CHAT_ID)){
              Serial.println("Correct CHAT_ID");
              handlePumpCommand(message,incomingChatId);
            }else{
              Serial.println("Message ignored: wrong CHAT_ID");
            }
          }
        }
      }

      searchPos=updatePos+12;
    }
  }
};
TelegramController telegram;

// WiFi manager
class WifiManager{
private:
  bool connecting=false;
  bool connectedMessageSent=false;
  unsigned long connectStart=0;
  unsigned long lastRetry=0;
  const unsigned long CONNECT_TIMEOUT=15000UL;
  const unsigned long RETRY_INTERVAL=1000UL;
public:
  void begin(){
    WiFi.begin(ssid,password);
    connecting=true;
    connectedMessageSent=false;
    connectStart=millis();
    lastRetry=millis();
    Serial.println("WiFi connecting...");
  }

  void update(){
    if(WiFi.status()==WL_CONNECTED){
      connecting=false;
      if(!connectedMessageSent){
        connectedMessageSent=true;
        Serial.println("WiFi connected successfully");
        Serial.print("IP address: ");
        Serial.println(WiFi.localIP());
        led.blinkOnce(100,2000);
        telegram.wifiConnected();
      }
      return;
    }

    if(!connecting){
      if(millis()-lastRetry>=RETRY_INTERVAL){
        WiFi.begin(ssid,password);
        connecting=true;
        connectStart=millis();
        lastRetry=millis();
        Serial.println("WiFi retry...");
      }
      return;
    }

    if(millis()-connectStart>=CONNECT_TIMEOUT){
      Serial.println("WiFi connection failed");
      connecting=false;
      lastRetry=millis();
      led.blinkOnce(1000,2000);
    }
  }

  bool isConnected(){
    return WiFi.status()==WL_CONNECTED;
  }
};
WifiManager wifi;

// NTP
WiFiUDP ntpUDP;
NTPClient timeClient(ntpUDP,"pool.ntp.org",19800,3600000);

// Clock controller
class Clock{
private:
  time_t epochTime=0;
  unsigned long lastClockMillis=0;
  unsigned long ntpStartTime=0;
  unsigned long ntpLastAttempt=0;
  const unsigned long NTP_RETRY_INTERVAL=500UL;
  const unsigned long NTP_TIMEOUT=5000UL;
  bool ntpFinished=false;

  const char* months[12]={
    "january","february","march","april","may","june",
    "july","august","september","october","november","december"
  };

  const char* weekdays[7]={
    "sunday","monday","tuesday","wednesday",
    "thursday","friday","saturday"
  };

  // Convert default date/time string to epoch
  time_t getDefaultEpoch(){
    int year,month,day,hour,minute,second;
    int result=sscanf(DEFAULT_DATETIME,"%*[^,], %d-%d-%d %d:%d:%d",&year,&month,&day,&hour,&minute,&second);

    if(result!=6){
      Serial.println("DEFAULT DATETIME ERROR");
      return 0;
    }

    struct tm t;
    memset(&t,0,sizeof(t));
    t.tm_year=year-1900;
    t.tm_mon=month-1;
    t.tm_mday=day;
    t.tm_hour=hour;
    t.tm_min=minute;
    t.tm_sec=second;

    time_t resultTime=mktime(&t);
    return resultTime+19800;
  }

  void storeTime(){
    struct tm* ti=localtime(&epochTime);
    if(!ti)return;

    int hour=ti->tm_hour;
    int min=ti->tm_min;
    bool pm=hour>=12;

    if(hour==0)hour=12;
    if(hour>12)hour-=12;

    char buf[16];
    sprintf(buf,"%02d:%02d.%s",hour,min,pm?"pm":"am");

    g_timeStr=buf;
    g_weekdayStr=weekdays[ti->tm_wday];
    g_monthStr=months[ti->tm_mon];
  }

  bool updateFromNTP(){
    if(timeClient.forceUpdate()){
      epochTime=timeClient.getEpochTime();
      lastClockMillis=millis();
      storeTime();
      return true;
    }
    return false;
  }

public:
  void begin(){
    led.begin();
    Serial.println("ESP8266 ON");

    epochTime=getDefaultEpoch();
    lastClockMillis=millis();
    storeTime();

    Serial.println("Default clock started");
    Serial.print("Time: ");
    Serial.println(g_timeStr);
    Serial.print("Weekday: ");
    Serial.println(g_weekdayStr);

    timeClient.begin();
    ntpStartTime=millis();
    ntpLastAttempt=0;
    ntpFinished=false;
  }

  void update(){
    unsigned long now=millis();

    // Local clock keeps running every second without internet. Losing WiFi/NTP does not reset it to the default time.
    while(now-lastClockMillis>=1000UL){
      lastClockMillis+=1000UL;
      epochTime++;
      storeTime();
    }

    // Try NTP when WiFi is available.
    if(!ntpFinished&&WiFi.status()==WL_CONNECTED){
      now=millis();

      if(now-ntpLastAttempt>=NTP_RETRY_INTERVAL){
        ntpLastAttempt=now;

        if(updateFromNTP()){
          ntpFinished=true;
          Serial.println("NTP time update SUCCESS");
          led.on();
          telegram.ntpSuccess();
          telegram.firstTemperatureUpdate(ntc.getTemperature());
        }
      }

      if(!ntpFinished&&now-ntpStartTime>=NTP_TIMEOUT){
        ntpFinished=true;
        Serial.println("NTP time update FAILED");
        Serial.println("Using local clock");
        led.blinkOnce(100,3000);
        storeTime();
        telegram.ntpFailed();
      }
    }

    // Periodically correct the local clock with NTP.
    if(WiFi.status()==WL_CONNECTED&&ntpFinished){
      if(timeClient.update()){
        epochTime=timeClient.getEpochTime();
        lastClockMillis=millis();
        storeTime();
        led.on();
      }
    }
  }
};
Clock clockObj;

// Water pump controller: automatic water change + Telegram manual tests.
class WaterPumpController{
private:
  enum PumpState{PUMP_IDLE,PUMP_OUT,PUMP_WAIT,PUMP_IN,PUMP_MANUAL_OUT,PUMP_MANUAL_IN};
  PumpState state=PUMP_IDLE;
  unsigned long stateStart=0;
  unsigned long pwmStartTime=0;
  bool completedToday=false;
  String lastScheduledDay="";
  const unsigned long MANUAL_OUT_TIME=5UL*60UL*1000UL;
  const unsigned long MANUAL_IN_TIME=(5UL*60UL+30UL)*1000UL;

  void startPumpPWM(int pin){
    // Only one pump can be active at a time.
    if(pin==PUMP_OUT_PIN){
      g_pumpOutActive=true;
      g_pumpInActive=false;
    }else if(pin==PUMP_IN_PIN){
      g_pumpOutActive=false;
      g_pumpInActive=true;
    }
    analogWrite(pin,PUMP_START_DUTY);
    pwmStartTime=millis();
  }

  void updatePumpPWM(int pin){
    unsigned long elapsed=millis()-pwmStartTime;
    if(elapsed>=SOFT_START_TIME){
      analogWrite(pin,PUMP_FULL_DUTY);
      return;
    }
    int duty=map(elapsed,0,SOFT_START_TIME,PUMP_START_DUTY,PUMP_FULL_DUTY);
    analogWrite(pin,duty);
  }

  void allOff(){
    analogWrite(PUMP_OUT_PIN,0);
    analogWrite(PUMP_IN_PIN,0);
    digitalWrite(PUMP_OUT_PIN,PUMP_OFF);
    digitalWrite(PUMP_IN_PIN,PUMP_OFF);
    g_pumpOutActive=false;
    g_pumpInActive=false;
  }

  bool isWaterChangeDay(){
    return g_weekdayStr=="sunday"||g_weekdayStr=="thursday";
  }

  bool is9AM(){
    if(g_timeStr.length()<8)return false;
    int hour=g_timeStr.substring(0,2).toInt();
    bool isAM=g_timeStr.endsWith(".am");
    return isAM&&hour==9;
  }

  void checkSchedule(){
    if(state!=PUMP_IDLE)return;
    if(!isWaterChangeDay()){
      completedToday=false;
      lastScheduledDay="";
      return;
    }
    String currentDay=g_weekdayStr+g_timeStr.substring(0,5);
    if(currentDay!=lastScheduledDay){
      if(!is9AM())return;
      if(completedToday)return;
      completedToday=true;
      lastScheduledDay=currentDay;
      Serial.println("==============================");
      Serial.println("AUTOMATIC WATER CHANGE STARTED");
      Serial.print("Day: "); Serial.println(g_weekdayStr);
      Serial.print("Time: "); Serial.println(g_timeStr);
      startWaterChange();
    }
  }

public:
  void begin(){
    pinMode(PUMP_OUT_PIN,OUTPUT);
    pinMode(PUMP_IN_PIN,OUTPUT);
    allOff();
    Serial.println("Water pump controller ready");
    Serial.println("Schedule: Sunday and Thursday at 9:00 AM");
    Serial.println("OUT: 7 minutes");
    Serial.println("WAIT: 53 minutes");
    Serial.println("IN: 7 minutes 30 seconds");
    Serial.println("Telegram manual tests enabled");
  }

  bool startManualOut(){
    if(state!=PUMP_IDLE)return false;
    allOff();
    startPumpPWM(PUMP_OUT_PIN);
    state=PUMP_MANUAL_OUT;
    stateStart=millis();
    Serial.println("MANUAL PUMP OUT TEST STARTED - 5 minutes");
    return true;
  }

  bool startManualIn(){
    if(state!=PUMP_IDLE)return false;
    allOff();
    startPumpPWM(PUMP_IN_PIN);
    state=PUMP_MANUAL_IN;
    stateStart=millis();
    Serial.println("MANUAL PUMP IN TEST STARTED - 5 minutes 30 seconds");
    return true;
  }

  void stopAll(){
    bool wasRunning=(state!=PUMP_IDLE);
    allOff();
    state=PUMP_IDLE;
    stateStart=0;
    pwmStartTime=0;
    Serial.println(wasRunning?"STOP: pump operation cancelled":"STOP: both pumps confirmed OFF");
  }

  void startWaterChange(){
    if(state!=PUMP_IDLE)return;
    allOff();
    startPumpPWM(PUMP_OUT_PIN);
    state=PUMP_OUT;
    stateStart=millis();
    telegram.waterChangeStarted();
  }

  void update(){
    unsigned long now=millis();
    if(state==PUMP_IDLE){checkSchedule(); return;}

    if(state==PUMP_OUT){
      updatePumpPWM(PUMP_OUT_PIN);
      if(now-stateStart>=OUT_TIME){
        analogWrite(PUMP_OUT_PIN,0);
        digitalWrite(PUMP_OUT_PIN,PUMP_OFF);
        g_pumpOutActive=false;
        Serial.println("Pump OUT OFF");
        Serial.println("Waiting 53 minutes...");
        telegram.pumpOutOff();
        state=PUMP_WAIT;
        stateStart=now;
      }
      return;
    }

    if(state==PUMP_WAIT){
      if(now-stateStart>=WAIT_TIME){
        allOff();
        Serial.println("53 minute wait finished");
        Serial.println("Pump IN ON - 7 minutes 30 seconds");
        startPumpPWM(PUMP_IN_PIN);
        telegram.pumpInOn();
        state=PUMP_IN;
        stateStart=now;
      }
      return;
    }

    if(state==PUMP_IN){
      updatePumpPWM(PUMP_IN_PIN);
      if(now-stateStart>=IN_TIME){
        allOff();
        Serial.println("Pump IN OFF");
        Serial.println("==============================");
        Serial.println("WATER CHANGE FINISHED");
        telegram.waterChangeFinished();
        state=PUMP_IDLE;
      }
      return;
    }

    if(state==PUMP_MANUAL_OUT){
      updatePumpPWM(PUMP_OUT_PIN);
      if(now-stateStart>=MANUAL_OUT_TIME){
        allOff();
        state=PUMP_IDLE;
        Serial.println("MANUAL PUMP OUT TEST FINISHED");
        telegram.sendMessage("PUMP OUT TEST FINISHED\nPump OUT OFF\nTime: "+g_timeStr);
      }
      return;
    }

    if(state==PUMP_MANUAL_IN){
      updatePumpPWM(PUMP_IN_PIN);
      if(now-stateStart>=MANUAL_IN_TIME){
        allOff();
        state=PUMP_IDLE;
        Serial.println("MANUAL PUMP IN TEST FINISHED");
        telegram.sendMessage("PUMP IN TEST FINISHED\nPump IN OFF\nTime: "+g_timeStr);
      }
      return;
    }
  }
};
WaterPumpController waterPump;

// Telegram command processing. Unknown messages return ESP status and command help.
void handlePumpCommand(String command,String chatId){
  command.trim();
  command.toLowerCase();
  Serial.print("Telegram command: ");
  Serial.println(command);

  if(command=="pump out test"){
    if(waterPump.startManualOut()){
      telegram.sendMessage("PUMP OUT TEST STARTED\nPump OUT ON using PWM\nDuration: 5 minutes");
    }else{
      telegram.sendMessage("PUMP TEST NOT STARTED\nAnother pump operation is already running.\nSend stop to stop the current operation.");
    }
    return;
  }

  if(command=="pump in test"){
    if(waterPump.startManualIn()){
      telegram.sendMessage("PUMP IN TEST STARTED\nPump IN ON using PWM\nDuration: 5 minutes 30 seconds");
    }else{
      telegram.sendMessage("PUMP TEST NOT STARTED\nAnother pump operation is already running.\nSend stop to stop the current operation.");
    }
    return;
  }

  if(command=="stop"){
    waterPump.stopAll();
    telegram.sendMessage("STOP COMMAND RECEIVED\nPump OUT: OFF\nPump IN: OFF\nManual and automatic pump operation stopped.");
    return;
  }

  telegram.sendStatus(chatId);
}

// Temperature Telegram interval
unsigned long lastTemperatureMessage=0;
const unsigned long TEMPERATURE_MESSAGE_INTERVAL=60UL*60UL*1000UL;

void setup(){
  Serial.begin(115200);
  analogWriteRange(1023);
  ntc.begin();
  telegram.begin();
  clockObj.begin();
  waterPump.begin();
  wifi.begin();
  g_ntcTemperature=ntc.getTemperature();
}

void loop(){
  led.update();
  wifi.update();
  ntc.update();
  g_ntcTemperature=ntc.getTemperature();
  clockObj.update();

  // Listen for Telegram messages.
  // Any message from CHAT_ID receives ESP status.
  telegram.listenerUpdate();

  if(millis()-lastTemperatureMessage>=TEMPERATURE_MESSAGE_INTERVAL){
    lastTemperatureMessage=millis();
    telegram.temperatureUpdate(g_ntcTemperature);
  }

  waterPump.update();
  yield();
}
