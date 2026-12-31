# SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""Documentation captures preserve the difference between home and operating channels."""
import time

WIRELESS = """<ZPSupportInfo><Wireless><WirelessInfo Name='Wireless Info'>
<WifiMode>0</WifiMode>
<WifiModeString>SONOSNET_MODE</WifiModeString>
<IdleState>0x00000000</IdleState>
<BusyClients>AUDIO_OUT, LOCAL_SONOSNET, NO_PRIMARY</BusyClients>
<SonosNetDisabled>0</SonosNetDisabled>
<ConnectionType>1</ConnectionType>
<ConnectionTypeString>SonosNet (Ethernet)</ConnectionTypeString>
</WirelessInfo></Wireless><!-- SDT: 0 ms --></ZPSupportInfo>"""

CABLE = """<ZPSupportInfo><File name='/proc/ath_rincon/status'>Debug info for INFRA mode at 1930610

Mode: INFRA (sonosnet)
Operating on channel 2437
   IEEE channel: 6
Home channel is 2437
   IEEE channel: 6
RF Chains: RX:4 TX:4
Noise Floor:    0 dBm (chain 0 ctl)
PHY errors since last reading/reset: 2978167
Region: 2</File></ZPSupportInfo>"""

STATION = """<ZPSupportInfo><File name='/proc/ath_rincon/status'>Debug info for INFRA mode at 1930522
Mode: INFRA (station)
Operating on channel 5280
 IEEE channel: 56
Home channel is 2412
 IEEE channel: 1
RF Chains: RX:2 TX:2
Noise Floor: -101 dBm (chain 0 ctl)
Noise Floor: -102 dBm (chain 1 ctl)
Noise Floor: -95 dBm (chain 2 ctl)
PHY errors since last reading/reset: 1917907
Region: 2
Node 02:11:22:33:44:73 - FROM 23 : TO 24 : STP 03 : MODEL 20.1: KEY 5</File></ZPSupportInfo>"""

def wireless(number, text):
    # Only the wired page was captured with tags.
    return (WIRELESS.replace('>1<', f'>{number}<').replace('SonosNet (Ethernet)', text)
            .replace('SONOSNET_MODE', 'STATION_MODE').replace('>0</WifiMode>', '>1</WifiMode>')
            .replace('LOCAL_SONOSNET, ', ''))


WIFI = wireless(5, 'WiFi')
CASES = [
    (WIRELESS, CABLE, 'cable'),
    (WIFI, STATION, 'WiFi 5 GHz ch 56'),
    (WIFI, STATION.replace('5280', '2437').replace('56', '6'), 'WiFi 2.4 GHz ch 6'),
    (wireless(3, 'Other radio'), STATION, 'Other radio 5 GHz ch 56'),
    (WIFI, STATION.replace('5280', '5925'), 'WiFi 6 GHz ch 56'),
    (WIFI, STATION.replace('5280', '3500'), 'WiFi 3500 ch 56'),
    (None, STATION, '-'), (WIFI, None, '-'), ('rubbish', STATION, '-'),
    (WIFI, 'rubbish', '-'), ('silent', 'silent', '-')
]


def status(handler, pages):
    # Hold the connection past the reader deadline without blocking other requests.
    index = ['/status/wireless', '/status/proc/ath_rincon/status'].index(handler.path)
    page = pages[index]
    if page == 'silent':
        time.sleep(3)
        handler.close_connection = True
        return
    body = (page or '').encode()
    handler.send_response(200 if page else 404)
    handler.send_header('Content-Length', str(len(body)))
    handler.end_headers()
    handler.wfile.write(body)
