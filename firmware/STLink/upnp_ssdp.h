#ifndef UPNP_SSDP_H
#define UPNP_SSDP_H
// ============================================================================
// STLink — UPnP MediaRenderer (8091) + SSDP (1900), with the description of the real Wireless Link
// (modelName "SoundTouch Wireless Link Adapter", UDN uuid:BO5EBO5E-F00D-F00D-FEED-<MAC>).
// S_TOUCH_PRO uses SetAVTransportURI + Play (playStreamUpnp) to play a standalone stream.
// ============================================================================
#include "stlink_state.h"
#include "audio_engine.h"
#include <WebServer.h>
#include <WiFiUdp.h>
#include <fcntl.h>
#include "lwip/sockets.h"

// V6.0.49: sockets in use out of the core's lwIP sockets. An fd without a socket gives -1 in fcntl.
int netSocketsUsed() {
  int n = 0;
  for (int fd = LWIP_SOCKET_OFFSET; fd < LWIP_SOCKET_OFFSET + CONFIG_LWIP_MAX_SOCKETS; fd++)
    if (lwip_fcntl(fd, F_GETFL, 0) >= 0) n++;
  return n;
}

WebServer serverUpnp(8091);
WiFiUDP ssdpUdp;
static String upnpPendingUrl, upnpPendingTitle;
static unsigned long lastSsdpNotifyMs = 0;

static String upnpDescXml() {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
         "<device><deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><friendlyName>" + xmlEscape(stlink.deviceName) + "</friendlyName>"
         "<manufacturer>Bose Corporation</manufacturer><manufacturerURL>http://www.bose.com</manufacturerURL><modelName>" STLINK_PRODUCT_NAME "</modelName>"
         "<modelNumber></modelNumber><modelDescription>Bose SoundTouch Wireless Streaming Audio Device</modelDescription><modelURL>http://www.bose.com</modelURL>"
         "<serialNumber>" + stlink.deviceId + "</serialNumber><UDN>uuid:BO5EBO5E-F00D-F00D-FEED-" + stlink.deviceId + "</UDN><serviceList>"
         "<service><serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType><serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>"
         "<SCPDURL>/Xml/AVTransport3.xml</SCPDURL><controlURL>/AVTransport/Control</controlURL><eventSubURL>/AVTransport/Event</eventSubURL></service>"
         "<service><serviceType>urn:schemas-upnp-org:service:ConnectionManager:1</serviceType><serviceId>urn:upnp-org:serviceId:ConnectionManager</serviceId>"
         "<SCPDURL>/Xml/ConnectionManager3.xml</SCPDURL><controlURL>/ConnectionManager/Control</controlURL><eventSubURL>/ConnectionManager/Event</eventSubURL></service>"
         "<service><serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType><serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>"
         "<SCPDURL>/Xml/RenderingControl3.xml</SCPDURL><controlURL>/RenderingControl/Control</controlURL><eventSubURL>/RenderingControl/Event</eventSubURL></service>"
         "</serviceList></device></root>";
}
static String soapResp(const String& action) {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:" + action + "Response xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\"/></s:Body></s:Envelope>";
}

void upnpBegin() {
  serverUpnp.on("/AVTransport/Control", HTTP_POST, []() {
    String b = serverUpnp.arg("plain");
    String act = serverUpnp.header("SOAPAction");
    if (b.indexOf("SetAVTransportURI") != -1 || act.indexOf("SetAVTransportURI") != -1) {
      upnpPendingUrl = xmlUnescape(xmlText(b, "CurrentURI"));
      int t1 = b.indexOf("&lt;dc:title&gt;"), t2 = b.indexOf("&lt;/dc:title&gt;");
      upnpPendingTitle = (t1 != -1 && t2 > t1) ? xmlUnescape(b.substring(t1 + 16, t2)) : "UPnP";
      serverUpnp.send(200, "text/xml", soapResp("SetAVTransportURI"));
      return;
    }
    if (b.indexOf(":Play") != -1 || act.indexOf("#Play") != -1) {
      if (upnpPendingUrl.length()) {
        ContentItem c{"UPNP", "", upnpPendingUrl, "UPnPUserName", upnpPendingTitle, "", false};
        upnpPendingUrl = "";
        selectContentItem(c, 0);
      } else if (stlink.source == "UPNP" && stlink.playStatus == "PAUSE_STATE") { audioEngine.togglePlayPause(); notifyNowPlaying(); }
      serverUpnp.send(200, "text/xml", soapResp("Play"));
      return;
    }
    if (b.indexOf(":Pause") != -1 || act.indexOf("#Pause") != -1) {
      if (stlink.playStatus == "PLAY_STATE") audioEngine.togglePlayPause();
      notifyNowPlaying();
      serverUpnp.send(200, "text/xml", soapResp("Pause"));
      return;
    }
    if (b.indexOf(":Stop") != -1 || act.indexOf("#Stop") != -1) {
      if (stlink.source == "UPNP") goStandby();
      serverUpnp.send(200, "text/xml", soapResp("Stop"));
      return;
    }
    serverUpnp.send(200, "text/xml", "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"><s:Body/></s:Envelope>");
  });
  auto desc = []() { serverUpnp.send(200, "text/xml", upnpDescXml()); };
  serverUpnp.on("/root.xml", HTTP_GET, desc);
  serverUpnp.on("/desc.xml", HTTP_GET, desc);
  serverUpnp.on(("/XD/BO5EBO5E-F00D-F00D-FEED-" + stlink.deviceId + ".xml").c_str(), HTTP_GET, desc);
  const char* hdrs[] = {"SOAPAction"};
  serverUpnp.collectHeaders(hdrs, 1);
  serverUpnp.begin();

  ssdpUdp.beginMulticast(IPAddress(239, 255, 255, 250), 1900);
}

static String ssdpLocation() { return "http://" + WiFi.localIP().toString() + ":8091/XD/BO5EBO5E-F00D-F00D-FEED-" + stlink.deviceId + ".xml"; }

static void ssdpNotify() {
  String n = "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=1800\r\nLOCATION: " + ssdpLocation() +
             "\r\nNT: urn:schemas-upnp-org:device:MediaRenderer:1\r\nNTS: ssdp:alive\r\nSERVER: Linux UPnP/1.0 Bose/27.0.6\r\nUSN: uuid:BO5EBO5E-F00D-F00D-FEED-" +
             stlink.deviceId + "::urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
  ssdpUdp.beginPacket(IPAddress(239, 255, 255, 250), 1900); ssdpUdp.print(n); ssdpUdp.endPacket();
}

void upnpLoop() {
  // V5.5.21: as zone master SSDP (1900) and UPnP (8091) were closed so 2 slaves would fit, and the Bose app no longer
  // saw the master. V6.0.49: with 0-1 slaves and free sockets they are reopened (the app sees it, like a Bose); with
  // 2+ slaves or almost no sockets they close again. zoneMasterStart closes them and this decides.
  extern volatile bool zmLean; extern volatile int zmSlavesOn;
  static bool zoneOpen = false;
  static unsigned long lastChk = 0, lastSockLog = 0;
  if (!zmLean) zoneOpen = false;   // outside a zone: always open (zoneMasterStop reopens them)
  else if (millis() - lastChk > 2000UL) {
    lastChk = millis();
    int used = netSocketsUsed(), freeS = CONFIG_LWIP_MAX_SOCKETS - used;
    if (!zoneOpen && zmSlavesOn <= 1 && freeS >= 4) {
      serverUpnp.begin(); ssdpUdp.beginMulticast(IPAddress(239, 255, 255, 250), 1900); zoneOpen = true;
      lastSsdpNotifyMs = 0;   // tell the app now
      sysLog("ZONE-M", "SSDP/UPnP open in the zone (slaves " + String(zmSlavesOn) + ", free sockets " + String(freeS) + "): the app sees the master");
    } else if (zoneOpen && (zmSlavesOn >= 2 || freeS <= 1)) {
      ssdpUdp.stop(); serverUpnp.stop(); zoneOpen = false;
      sysLog("ZONE-M", "SSDP/UPnP closed (slaves " + String(zmSlavesOn) + ", free sockets " + String(freeS) + ")");
    }
    if (millis() - lastSockLog > 60000UL) {
      lastSockLog = millis();
      sysLog("ZONE-M", "sockets " + String(used) + "/" + String(CONFIG_LWIP_MAX_SOCKETS) + ", slaves " + String(zmSlavesOn) + ", SSDP " + (zoneOpen ? "open" : "closed"));
    }
  }
  if (zmLean && !zoneOpen) return;
  serverUpnp.handleClient();
  if (millis() - lastSsdpNotifyMs > 60000UL) { lastSsdpNotifyMs = millis(); ssdpNotify(); }
  int ps = ssdpUdp.parsePacket();
  if (ps > 0) {
    char buf[600];
    int len = ssdpUdp.read(buf, sizeof(buf) - 1);
    if (len > 0) {
      buf[len] = 0;
      String r(buf);
      if (r.indexOf("M-SEARCH") != -1 && (r.indexOf("MediaRenderer") != -1 || r.indexOf("ssdp:all") != -1 || r.indexOf("upnp:rootdevice") != -1)) {
        String resp = "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: " + ssdpLocation() +
                      "\r\nSERVER: Linux UPnP/1.0 Bose/27.0.6\r\nST: urn:schemas-upnp-org:device:MediaRenderer:1\r\nUSN: uuid:BO5EBO5E-F00D-F00D-FEED-" +
                      stlink.deviceId + "::urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
        ssdpUdp.beginPacket(ssdpUdp.remoteIP(), ssdpUdp.remotePort()); ssdpUdp.print(resp); ssdpUdp.endPacket();
      }
    }
  }
}

#endif
