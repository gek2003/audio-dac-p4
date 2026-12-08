#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
test_dlna.py — прогон DLNA-рендерера без телефона (шаги 1–8).

Запуск с ПК в той же сети:
    python tools/test_dlna.py [ip_плеера]

Шаг 1 — главный вестник: если multicast-ответ не пришёл, дело в мосте
P4<->C6 (SSDP до lwIP не доходит), и дальнейшие шаги бессмысленны — сначала
чинить проход multicast (см. code_review_plan.md, P2-8, этап 0).

Ловушка шага 6: URL с & и < проверяет экранирование SOAP-аргументов
(xml_unescape в dlna_renderer.c).
"""

import socket
import sys
import time
import http.client
import urllib.parse
import re

SSDP_ADDR = "239.255.255.250"
SSDP_PORT = 1900

def fail(msg):
    print(f"  FAIL: {msg}")

def ok(msg):
    print(f"  OK: {msg}")

# ------------------------------------------------------------------ шаг 1
def step1():
    print("Шаг 1. M-SEARCH (multicast) — ждём уникаст-ответ с LOCATION")
    msg = "\r\n".join([
        "M-SEARCH * HTTP/1.1",
        f"HOST: {SSDP_ADDR}:{SSDP_PORT}",
        'MAN: "ssdp:discover"',
        "MX: 3",
        "ST: ssdp:all",
        "", "",
    ]).encode()
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(5.0)
    try:
        s.sendto(msg, (SSDP_ADDR, SSDP_PORT))
        end = time.time() + 5.0
        replies = []
        while time.time() < end:
            try:
                data, addr = s.recvfrom(4096)
                text = data.decode("utf-8", "replace")
                if text.startswith("HTTP/1.1 200"):
                    replies.append((addr, text))
            except socket.timeout:
                break
        if not replies:
            fail("ответов нет — multicast до lwIP на мосту P4<->C6 не проходит; "
                 "дальше без чинки не идти")
            return None
        # проверка LOCATION: это должен быть АДРЕС ПЛЕЕРА, не 239.255.x и не наш
        for addr, text in replies:
            for line in text.split("\r\n"):
                if line.lower().startswith("location:"):
                    loc = line.split(":", 1)[1].strip()
                    ip = loc.split("//")[1].split("/")[0]
                    if ip.startswith("239."):
                        fail(f"LOCATION содержит мультикаст-адрес: {loc}")
                    else:
                        ok(f"ответ от {addr[0]}: {loc}")
                    return addr[0]
        fail("ответы есть, но без LOCATION")
        return replies[0][0] if replies else None
    finally:
        s.close()

# ------------------------------------------------------------------ шаг 2
def step2(ip):
    print("Шаг 2. GET /description.xml")
    conn = http.client.HTTPConnection(ip, 80, timeout=5)
    conn.request("GET", "/description.xml")
    r = conn.getresponse()
    body = r.read().decode("utf-8", "replace")
    if r.status != 200:
        fail(f"статус {r.status}")
        return
    checks = {
        "MediaRenderer": "deviceType" in body,
        "UDN/uuid": "uuid:" in body,
        "dlna:X_DLNADOC": "X_DLNADOC" in body,
        "serviceList": "<serviceList>" in body,
        "AVTransport": "AVTransport:1" in body,
    }
    for name, passed in checks.items():
        ok(name) if passed else fail(name)
    conn.close()

# ------------------------------------------------------------------ шаг 3
def step3(ip):
    print("Шаг 3. SCPD x3")
    for path in ("/scpd/AVTransport.xml", "/scpd/RenderingControl.xml",
                 "/scpd/ConnectionManager.xml"):
        conn = http.client.HTTPConnection(ip, 80, timeout=5)
        conn.request("GET", path)
        r = conn.getresponse()
        body = r.read().decode("utf-8", "replace")
        good = r.status == 200 and "<actionList>" in body
        (ok if good else fail)(f"{path} -> {r.status}")
        conn.close()

# ------------------------------------------------------------------ шаг 4
def soap(ip, svc, action, args=""):
    """SOAP-запрос; возвращает (статус, тело_ответа)."""
    body = (
        '<?xml version="1.0" encoding="UTF-8"?>'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">'
        f"<s:Body><u:{action} xmlns:u=\"{svc}\">{args}</u:{action}></s:Body>"
        "</s:Envelope>")
    conn = http.client.HTTPConnection(ip, 80, timeout=8)
    conn.request("POST", "/ctrl/" + svc.rsplit(":", 2)[0].split(":")[-1],
                 body=body, headers={
                     "SOAPACTION": f'"{svc}#{action}"',
                     "Content-Type": "text/xml; charset=\"utf-8\"",
                 })
    r = conn.getresponse()
    data = r.read().decode("utf-8", "replace")
    conn.close()
    return r.status, data

CM = "urn:schemas-upnp-org:service:ConnectionManager:1"
AVT = "urn:schemas-upnp-org:service:AVTransport:1"
RCS = "urn:schemas-upnp-org:service:RenderingControl:1"

def step4(ip):
    print("Шаг 4. CM#GetProtocolInfo")
    st, data = soap(ip, CM, "GetProtocolInfo")
    good = st == 200 and "audio/mpeg" in data
    (ok if good else fail)(f"статус {st}, audio/mpeg {'есть' if 'audio/mpeg' in data else 'НЕТ'}")

def step5(ip):
    print("Шаг 5. AVT#GetTransportInfo")
    st, data = soap(ip, AVT, "GetTransportInfo",
                    "<InstanceID>0</InstanceID>")
    state = "NO_MEDIA_PRESENT"
    for tag in ("NO_MEDIA_PRESENT", "STOPPED", "PLAYING", "PAUSED_PLAYBACK"):
        if f"<CurrentTransportState>{tag}</CurrentTransportState>" in data:
            state = tag
            break
    (ok if st == 200 else fail)(f"статус {st}, состояние {state}")
    return state

def step6(ip):
    print("Шаг 6. AVT#SetAVTransportURI — ловушка entities (& и < в URL)")
    tricky = "http://nas/audio?a=1&b=2&name=breakfast<ep>.mp3"
    args = f"<InstanceID>0</InstanceID><CurrentURI>{tricky}</CurrentURI>"
    st, data = soap(ip, AVT, "SetAVTransportURI", args)
    (ok if st == 200 else fail)(f"статус {st}")
    if st == 200:
        st, data = soap(ip, AVT, "GetMediaInfo", "<InstanceID>0</InstanceID>")
        if st == 200:
            env_ok = "Envelope>" in data
            esc_ok = "&amp;" in data or "&lt;" in data
            if env_ok and esc_ok:
                ok("GetMediaInfo: XML валиден, entities экранированы")
            else:
                fail("GetMediaInfo: " + ("конверт не валиден" if not env_ok
                     else "entities не экранированы"))
        else:
            fail(f"GetMediaInfo: {st}")

def step7(ip):
    print("Шаг 7. RCS громкость: GetVolume -> SetVolume(50) -> GetVolumeDB")
    st, d = soap(ip, RCS, "GetVolume", "<InstanceID>0</InstanceID><Channel>Master</Channel>")
    if st != 200:
        fail(f"GetVolume: {st}")
        return
    m = re.search(r"<CurrentVolume>(\d+)</CurrentVolume>", d)
    if not m:
        fail("GetVolume: нет CurrentVolume в ответе")
        return
    before = int(m.group(1))
    st, d = soap(ip, RCS, "SetVolume",
                 "<InstanceID>0</InstanceID><Channel>Master</Channel><DesiredVolume>50</DesiredVolume>")
    ok(f"SetVolume(50): {st}") if st == 200 else fail(f"SetVolume: {st}")
    st, d = soap(ip, RCS, "GetVolumeDB", "<InstanceID>0</InstanceID><Channel>Master</Channel>")
    m = re.search(r"<CurrentVolume>(-?\d+)</CurrentVolume>", d)
    if m:
        db = int(m.group(1))
        expect = round(-50 * 1.275)
        ok(f"GetVolumeDB -> {db} дБ (ожидание ~{expect})") if abs(db - expect) <= 1 else \
            fail(f"GetVolumeDB -> {db}, ожидание ~{expect}")
    else:
        fail("GetVolumeDB: нет CurrentVolume в ответе")

def step8(ip):
    print("Шаг 8. AVT#Play / GetPositionInfo / Seek (радио -> 710)")
    st, d = soap(ip, AVT, "Play", "<InstanceID>0</InstanceID><Speed>1</Speed>")
    (ok if st == 200 else fail)(f"Play: {st}")
    st, d = soap(ip, AVT, "GetPositionInfo", "<InstanceID>0</InstanceID>")
    (ok if st == 200 else fail)(f"GetPositionInfo: {st}")
    st, d = soap(ip, AVT, "Seek",
                 "<InstanceID>0</InstanceID><Unit>REL_TIME</Unit><Target>00:00:10</Target>")
    # радиопоток: SOAP-ошибка 710; файл: 200
    good = (st == 200) or (st == 500 and "710" in d)
    (ok if good else fail)(f"Seek: {st} {'710 (радио)' if st != 200 else 'файл'}")

def main():
    ip = sys.argv[1] if len(sys.argv) > 1 else step1()
    if not ip:
        sys.exit(1)
    print(f"\nПлеер: {ip}:80\n")
    step2(ip)
    step3(ip)
    step4(ip)
    step5(ip)
    step6(ip)
    step7(ip)
    step8(ip)
    print("\nГотово. Далее — телефон с DLNA-контроллером (BubbleUPnP и т.п.).")

if __name__ == "__main__":
    main()
