#include "vocat_upnp.h"
#include "vocat_audio.h"
#include "vocat_config.h"
#include "vocat_net.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "vocat_upnp";

#define SSDP_MCAST_ADDR "239.255.255.250"
#define SSDP_PORT       1900

/* =========================================================================
 * Minimal XML Helpers for UPnP SOAP
 * ========================================================================= */

static void xml_unescape(char *s)
{
    char *r = s, *w = s;
    while (*r) {
        if (*r == '&') {
            if (strncmp(r, "&amp;", 5) == 0)       { *w++ = '&';  r += 5; continue; }
            if (strncmp(r, "&lt;", 4) == 0)        { *w++ = '<';  r += 4; continue; }
            if (strncmp(r, "&gt;", 4) == 0)        { *w++ = '>';  r += 4; continue; }
            if (strncmp(r, "&quot;", 6) == 0)      { *w++ = '"';  r += 6; continue; }
            if (strncmp(r, "&apos;", 6) == 0)      { *w++ = '\''; r += 6; continue; }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

static bool xml_extract_tag(const char *xml, const char *tag, char *out, size_t out_len)
{
    char open_tag[64];
    char close_tag[64];
    snprintf(open_tag, sizeof(open_tag), "<%s>", tag);
    snprintf(close_tag, sizeof(close_tag), "</%s>", tag);

    const char *start = strstr(xml, open_tag);
    if (!start) {
        /* Try with attributes like <CurrentURI xmlns="..."> */
        snprintf(open_tag, sizeof(open_tag), "<%s ", tag);
        start = strstr(xml, open_tag);
        if (!start) return false;
        start = strchr(start, '>');
        if (!start) return false;
        start++;
    } else {
        start += strlen(open_tag);
    }

    const char *end = strstr(start, close_tag);
    if (!end || end < start) return false;

    size_t len = (size_t)(end - start);
    if (len >= out_len) len = out_len - 1;
    memcpy(out, start, len);
    out[len] = '\0';
    xml_unescape(out);
    return true;
}

static void xml_escape_copy(const char *src, char *dst, size_t dst_len)
{
    size_t w = 0;
    for (size_t i = 0; src && src[i] && w + 6 < dst_len; ++i) {
        switch (src[i]) {
            case '&': memcpy(dst + w, "&amp;", 5); w += 5; break;
            case '<': memcpy(dst + w, "&lt;", 4);  w += 4; break;
            case '>': memcpy(dst + w, "&gt;", 4);  w += 4; break;
            default:  dst[w++] = src[i]; break;
        }
    }
    dst[w] = '\0';
}

/* =========================================================================
 * UPnP XML Description & SCPD Handlers
 * ========================================================================= */

static esp_err_t upnp_desc_handler(httpd_req_t *req)
{
    vocat_config_t cfg;
    vocat_config_get(&cfg);
    char ip[32];
    vocat_net_get_ip(ip, sizeof(ip));
    char safe_name[96];
    xml_escape_copy(cfg.device_name, safe_name, sizeof(safe_name));

    char *xml = malloc(2048);
    if (!xml) return ESP_ERR_NO_MEM;

    snprintf(xml, 2048,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
        "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
        "  <device>\n"
        "    <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>\n"
        "    <friendlyName>%s</friendlyName>\n"
        "    <manufacturer>CustomVoCat</manufacturer>\n"
        "    <modelName>ESP-VoCat v1.2</modelName>\n"
        "    <modelNumber>1.2</modelNumber>\n"
        "    <UDN>uuid:%s</UDN>\n"
        "    <presentationURL>http://%s/</presentationURL>\n"
        "    <serviceList>\n"
        "      <service>\n"
        "        <serviceType>urn:schemas-upnp-org:service:AVTransport:1</serviceType>\n"
        "        <serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>\n"
        "        <SCPDURL>/upnp/avtransport.xml</SCPDURL>\n"
        "        <controlURL>/upnp/control/avtransport</controlURL>\n"
        "        <eventSubURL>/upnp/event/avtransport</eventSubURL>\n"
        "      </service>\n"
        "      <service>\n"
        "        <serviceType>urn:schemas-upnp-org:service:RenderingControl:1</serviceType>\n"
        "        <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>\n"
        "        <SCPDURL>/upnp/renderingcontrol.xml</SCPDURL>\n"
        "        <controlURL>/upnp/control/renderingcontrol</controlURL>\n"
        "        <eventSubURL>/upnp/event/renderingcontrol</eventSubURL>\n"
        "      </service>\n"
        "    </serviceList>\n"
        "  </device>\n"
        "</root>\n",
        safe_name, vocat_config_get_uuid(), ip);

    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    esp_err_t ret = httpd_resp_send(req, xml, HTTPD_RESP_USE_STRLEN);
    free(xml);
    return ret;
}

static const char AVT_SCPD_XML[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
    "  <actionList>\n"
    "    <action><name>SetAVTransportURI</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>CurrentURI</name><direction>in</direction><relatedStateVariable>AVTransportURI</relatedStateVariable></argument>"
    "      <argument><name>CurrentURIMetaData</name><direction>in</direction><relatedStateVariable>AVTransportURIMetaData</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>Play</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Speed</name><direction>in</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>Pause</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>Stop</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>GetTransportInfo</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>CurrentTransportState</name><direction>out</direction><relatedStateVariable>TransportState</relatedStateVariable></argument>"
    "      <argument><name>CurrentTransportStatus</name><direction>out</direction><relatedStateVariable>TransportStatus</relatedStateVariable></argument>"
    "      <argument><name>CurrentSpeed</name><direction>out</direction><relatedStateVariable>TransportPlaySpeed</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>GetPositionInfo</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Track</name><direction>out</direction><relatedStateVariable>CurrentTrack</relatedStateVariable></argument>"
    "      <argument><name>TrackDuration</name><direction>out</direction><relatedStateVariable>CurrentTrackDuration</relatedStateVariable></argument>"
    "      <argument><name>TrackURI</name><direction>out</direction><relatedStateVariable>CurrentTrackURI</relatedStateVariable></argument>"
    "      <argument><name>RelTime</name><direction>out</direction><relatedStateVariable>RelativeTimePosition</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "  </actionList>\n"
    "  <serviceStateTable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AVTransportURI</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>AVTransportURIMetaData</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>TransportState</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>TransportStatus</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>TransportPlaySpeed</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrack</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrackDuration</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>CurrentTrackURI</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>RelativeTimePosition</name><dataType>string</dataType></stateVariable>\n"
    "  </serviceStateTable>\n"
    "</scpd>\n";

static const char RC_SCPD_XML[] =
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
    "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">\n"
    "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
    "  <actionList>\n"
    "    <action><name>GetVolume</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "      <argument><name>CurrentVolume</name><direction>out</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>SetVolume</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "      <argument><name>DesiredVolume</name><direction>in</direction><relatedStateVariable>Volume</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>GetMute</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "      <argument><name>CurrentMute</name><direction>out</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "    <action><name>SetMute</name><argumentList>"
    "      <argument><name>InstanceID</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_InstanceID</relatedStateVariable></argument>"
    "      <argument><name>Channel</name><direction>in</direction><relatedStateVariable>A_ARG_TYPE_Channel</relatedStateVariable></argument>"
    "      <argument><name>DesiredMute</name><direction>in</direction><relatedStateVariable>Mute</relatedStateVariable></argument>"
    "    </argumentList></action>\n"
    "  </actionList>\n"
    "  <serviceStateTable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_InstanceID</name><dataType>ui4</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>A_ARG_TYPE_Channel</name><dataType>string</dataType></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>Volume</name><dataType>ui2</dataType><allowedValueRange><minimum>0</minimum><maximum>100</maximum></allowedValueRange></stateVariable>\n"
    "    <stateVariable sendEvents=\"no\"><name>Mute</name><dataType>boolean</dataType></stateVariable>\n"
    "  </serviceStateTable>\n"
    "</scpd>\n";

static esp_err_t upnp_avt_scpd_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, AVT_SCPD_XML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t upnp_rc_scpd_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    return httpd_resp_send(req, RC_SCPD_XML, HTTPD_RESP_USE_STRLEN);
}

static char *read_req_body(httpd_req_t *req, size_t max_bytes)
{
    size_t len = req->content_len;
    if (len > max_bytes) len = max_bytes;
    char *buf = malloc(len + 1);
    if (!buf) return NULL;
    size_t got = 0;
    while (got < len) {
        int r = httpd_req_recv(req, buf + got, len - got);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    return buf;
}

static esp_err_t send_soap_resp(httpd_req_t *req, const char *service, const char *action, const char *inner)
{
    char *resp = malloc(1536);
    if (!resp) return ESP_ERR_NO_MEM;
    snprintf(resp, 1536,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
        "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
        "<s:Body><u:%sResponse xmlns:u=\"urn:schemas-upnp-org:service:%s:1\">"
        "%s"
        "</u:%sResponse></s:Body></s:Envelope>",
        action, service, inner ? inner : "", action);
    httpd_resp_set_type(req, "text/xml; charset=\"utf-8\"");
    esp_err_t ret = httpd_resp_send(req, resp, HTTPD_RESP_USE_STRLEN);
    free(resp);
    return ret;
}

static void fmt_hhmmss(uint32_t sec, char *out, size_t len)
{
    snprintf(out, len, "%02lu:%02lu:%02lu",
             (unsigned long)(sec / 3600),
             (unsigned long)((sec % 3600) / 60),
             (unsigned long)(sec % 60));
}

static esp_err_t upnp_avt_control_handler(httpd_req_t *req)
{
    char soap_action[128] = {0};
    httpd_req_get_hdr_value_str(req, "SOAPACTION", soap_action, sizeof(soap_action));
    if (!soap_action[0]) {
        httpd_req_get_hdr_value_str(req, "SOAPAction", soap_action, sizeof(soap_action));
    }
    char *body = read_req_body(req, 8192);
    if (!body) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "UPnP AVTransport: %s", soap_action);

    if (strstr(soap_action, "SetAVTransportURI") || strstr(body, "SetAVTransportURI")) {
        char uri[384] = {0};
        if (xml_extract_tag(body, "CurrentURI", uri, sizeof(uri))) {
            vocat_media_set_uri(uri);
        }
        free(body);
        return send_soap_resp(req, "AVTransport", "SetAVTransportURI", "");
    }
    if (strstr(soap_action, "#Play") || strstr(body, ":Play") || strstr(body, "<Play")) {
        vocat_media_play();
        free(body);
        return send_soap_resp(req, "AVTransport", "Play", "");
    }
    if (strstr(soap_action, "#Pause") || strstr(body, "Pause")) {
        vocat_media_pause();
        free(body);
        return send_soap_resp(req, "AVTransport", "Pause", "");
    }
    if (strstr(soap_action, "#Stop") || strstr(body, "Stop")) {
        vocat_media_stop();
        free(body);
        return send_soap_resp(req, "AVTransport", "Stop", "");
    }
    if (strstr(soap_action, "GetTransportInfo") || strstr(body, "GetTransportInfo")) {
        vocat_media_status_t st;
        vocat_media_get_status(&st);
        const char *state_str = (st.state == VOCAT_MEDIA_PLAYING) ? "PLAYING" :
                                (st.state == VOCAT_MEDIA_PAUSED)  ? "PAUSED_PLAYBACK" : "STOPPED";
        char inner[256];
        snprintf(inner, sizeof(inner),
                 "<CurrentTransportState>%s</CurrentTransportState>"
                 "<CurrentTransportStatus>OK</CurrentTransportStatus>"
                 "<CurrentSpeed>1</CurrentSpeed>", state_str);
        free(body);
        return send_soap_resp(req, "AVTransport", "GetTransportInfo", inner);
    }
    if (strstr(soap_action, "GetPositionInfo") || strstr(body, "GetPositionInfo")) {
        vocat_media_status_t st;
        vocat_media_get_status(&st);
        char rel[16], dur[16], safe_uri[512];
        fmt_hhmmss(st.position_sec, rel, sizeof(rel));
        fmt_hhmmss(st.duration_sec, dur, sizeof(dur));
        xml_escape_copy(st.uri, safe_uri, sizeof(safe_uri));
        char inner[1024];
        snprintf(inner, sizeof(inner),
                 "<Track>1</Track><TrackDuration>%s</TrackDuration>"
                 "<TrackMetaData></TrackMetaData><TrackURI>%s</TrackURI>"
                 "<RelTime>%s</RelTime><AbsTime>%s</AbsTime>"
                 "<RelCount>0</RelCount><AbsCount>0</AbsCount>",
                 dur, safe_uri, rel, rel);
        free(body);
        return send_soap_resp(req, "AVTransport", "GetPositionInfo", inner);
    }
    if (strstr(soap_action, "GetMediaInfo") || strstr(body, "GetMediaInfo")) {
        vocat_media_status_t st;
        vocat_media_get_status(&st);
        char dur[16], safe_uri[512];
        fmt_hhmmss(st.duration_sec, dur, sizeof(dur));
        xml_escape_copy(st.uri, safe_uri, sizeof(safe_uri));
        char inner[1024];
        snprintf(inner, sizeof(inner),
                 "<NrTracks>1</NrTracks><MediaDuration>%s</MediaDuration>"
                 "<CurrentURI>%s</CurrentURI><CurrentURIMetaData></CurrentURIMetaData>"
                 "<NextURI></NextURI><NextURIMetaData></NextURIMetaData>"
                 "<PlayMedium>NETWORK</PlayMedium><RecordMedium>NOT_IMPLEMENTED</RecordMedium>"
                 "<WriteStatus>NOT_IMPLEMENTED</WriteStatus>",
                 dur, safe_uri);
        free(body);
        return send_soap_resp(req, "AVTransport", "GetMediaInfo", inner);
    }

    free(body);
    return send_soap_resp(req, "AVTransport", "Unknown", "");
}

static esp_err_t upnp_rc_control_handler(httpd_req_t *req)
{
    char soap_action[128] = {0};
    httpd_req_get_hdr_value_str(req, "SOAPACTION", soap_action, sizeof(soap_action));
    if (!soap_action[0]) {
        httpd_req_get_hdr_value_str(req, "SOAPAction", soap_action, sizeof(soap_action));
    }
    char *body = read_req_body(req, 4096);
    if (!body) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "UPnP RenderingControl: %s", soap_action);

    if (strstr(soap_action, "SetVolume") || strstr(body, "SetVolume")) {
        char val[16] = {0};
        if (xml_extract_tag(body, "DesiredVolume", val, sizeof(val))) {
            int v = atoi(val);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            vocat_media_set_volume((uint8_t)v);
        }
        free(body);
        return send_soap_resp(req, "RenderingControl", "SetVolume", "");
    }
    if (strstr(soap_action, "GetVolume") || strstr(body, "GetVolume")) {
        char inner[64];
        snprintf(inner, sizeof(inner), "<CurrentVolume>%u</CurrentVolume>",
                 (unsigned)vocat_media_get_volume());
        free(body);
        return send_soap_resp(req, "RenderingControl", "GetVolume", inner);
    }
    if (strstr(soap_action, "SetMute") || strstr(body, "SetMute")) {
        char val[16] = {0};
        if (xml_extract_tag(body, "DesiredMute", val, sizeof(val))) {
            bool m = (val[0] == '1' || val[0] == 't' || val[0] == 'T');
            vocat_media_set_mute(m);
        }
        free(body);
        return send_soap_resp(req, "RenderingControl", "SetMute", "");
    }
    if (strstr(soap_action, "GetMute") || strstr(body, "GetMute")) {
        char inner[64];
        snprintf(inner, sizeof(inner), "<CurrentMute>%d</CurrentMute>",
                 vocat_media_get_mute() ? 1 : 0);
        free(body);
        return send_soap_resp(req, "RenderingControl", "GetMute", inner);
    }

    free(body);
    return send_soap_resp(req, "RenderingControl", "Unknown", "");
}

esp_err_t vocat_upnp_register_http(httpd_handle_t server)
{
    const httpd_uri_t uris[] = {
        { .uri = "/upnp/description.xml",          .method = HTTP_GET,  .handler = upnp_desc_handler },
        { .uri = "/upnp/avtransport.xml",          .method = HTTP_GET,  .handler = upnp_avt_scpd_handler },
        { .uri = "/upnp/renderingcontrol.xml",     .method = HTTP_GET,  .handler = upnp_rc_scpd_handler },
        { .uri = "/upnp/control/avtransport",      .method = HTTP_POST, .handler = upnp_avt_control_handler },
        { .uri = "/upnp/control/renderingcontrol", .method = HTTP_POST, .handler = upnp_rc_control_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); ++i) {
        httpd_register_uri_handler(server, &uris[i]);
    }
    ESP_LOGI(TAG, "UPnP AV / DLNA MediaRenderer HTTP endpoints registered");
    return ESP_OK;
}

/* =========================================================================
 * SSDP UDP Multicast Responder + Periodic Alive Announcements
 * ========================================================================= */

static void send_ssdp_notify(int sock, const char *ip, const char *nt)
{
    char msg[512];
    int n = snprintf(msg, sizeof(msg),
        "NOTIFY * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "LOCATION: http://%s:80/upnp/description.xml\r\n"
        "NT: %s\r\n"
        "NTS: ssdp:alive\r\n"
        "SERVER: ESP32-S3/5.5 UPnP/1.0 CustomVoCat/1.0\r\n"
        "USN: uuid:%s::%s\r\n\r\n",
        ip, nt, vocat_config_get_uuid(), nt);

    struct sockaddr_in dst = {0};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(SSDP_PORT);
    inet_aton(SSDP_MCAST_ADDR, &dst.sin_addr);
    sendto(sock, msg, n, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void send_ssdp_reply(int sock, const struct sockaddr_in *src, const char *ip, const char *st)
{
    char msg[512];
    int n = snprintf(msg, sizeof(msg),
        "HTTP/1.1 200 OK\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "EXT:\r\n"
        "LOCATION: http://%s:80/upnp/description.xml\r\n"
        "SERVER: ESP32-S3/5.5 UPnP/1.0 CustomVoCat/1.0\r\n"
        "ST: %s\r\n"
        "USN: uuid:%s::%s\r\n\r\n",
        ip, st, vocat_config_get_uuid(), st);
    sendto(sock, msg, n, 0, (const struct sockaddr *)src, sizeof(*src));
}

static void ssdp_task(void *arg)
{
    (void)arg;
    while (vocat_net_get_state() != VOCAT_NET_CONNECTED) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "SSDP socket failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SSDP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "SSDP bind failed (errno=%d)", errno);
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    struct ip_mreq mreq = {0};
    inet_aton(SSDP_MCAST_ADDR, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(INADDR_ANY);
    setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq));

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ESP_LOGI(TAG, "SSDP responder active on %s:%d", SSDP_MCAST_ADDR, SSDP_PORT);

    static const char *const k_targets[] = {
        "upnp:rootdevice",
        "urn:schemas-upnp-org:device:MediaRenderer:1",
        "urn:schemas-upnp-org:service:AVTransport:1",
        "urn:schemas-upnp-org:service:RenderingControl:1",
    };

    char rx[768];
    TickType_t last_notify = 0;

    while (1) {
        char ip[32];
        vocat_net_get_ip(ip, sizeof(ip));

        if (strcmp(ip, "0.0.0.0") != 0 &&
            (last_notify == 0 || (xTaskGetTickCount() - last_notify) > pdMS_TO_TICKS(60000))) {
            for (size_t i = 0; i < sizeof(k_targets) / sizeof(k_targets[0]); ++i) {
                send_ssdp_notify(sock, ip, k_targets[i]);
            }
            last_notify = xTaskGetTickCount();
        }

        struct sockaddr_in src = {0};
        socklen_t srclen = sizeof(src);
        int len = recvfrom(sock, rx, sizeof(rx) - 1, 0, (struct sockaddr *)&src, &srclen);
        if (len <= 0) continue;
        rx[len] = '\0';

        if (strncmp(rx, "M-SEARCH", 8) == 0 && strcmp(ip, "0.0.0.0") != 0) {
            if (strstr(rx, "ssdp:all") || strstr(rx, "MediaRenderer") || strstr(rx, "AVTransport")) {
                for (size_t i = 0; i < sizeof(k_targets) / sizeof(k_targets[0]); ++i) {
                    send_ssdp_reply(sock, &src, ip, k_targets[i]);
                }
            } else if (strstr(rx, "upnp:rootdevice")) {
                send_ssdp_reply(sock, &src, ip, "upnp:rootdevice");
            }
        }
    }
}

esp_err_t vocat_upnp_start_ssdp(void)
{
    xTaskCreatePinnedToCoreWithCaps(ssdp_task, "vocat_ssdp", 4096, NULL, 3, NULL, 0,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return ESP_OK;
}
