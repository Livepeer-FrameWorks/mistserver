#!/usr/bin/env python3
"""The controller searches the network for devices only when asked, and serves cameras added by hand either way."""
from pathlib import Path
import socket
import sys
import time
from controller_capacity_lifecycle_integration import Fixture, until

build = Path(sys.argv[1]).resolve()
SEARCH = 'Searching the network for devices'


def log(fixture):
    path = fixture.root / 'mist.log'
    return path.read_text(errors='replace') if path.exists() else ''


def run(check):
    fixture = Fixture(build / 'MistController', None)
    fixture.env['MIST_API_TRUST_LOCAL'] = '1'
    failed = True
    try:
        fixture.start(streams_override={})
        fixture.create_account('tester')
        check(fixture)
        failed = False
    finally:
        fixture.close(failed)


def off_by_default(fixture):
    assert fixture.request({'camera_config': {}})['camera_config']['device_discovery'] is False, 'discovery is on by default'
    # An account and a protocol are configured, so a pass of the device loop starts a wanted search.
    time.sleep(12)
    assert SEARCH not in log(fixture), 'the controller searched the network without being asked'


def added_by_hand(fixture):
    fixture.request({'camera_config': {'device_discovery': False}})
    # The device loop prepares the protocols in its first pass after there is an account.
    time.sleep(12)
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as camera:
        camera.bind(('127.0.0.1', 0))
        camera.settimeout(20)
        listed = fixture.request({'camera_update': {'protocol': 'visca', 'host': '127.0.0.1',
                                                    'port': camera.getsockname()[1], 'name': 'by hand'}})
        assert len(listed['camera_list']) == 1, listed
        try:
            packet, _ = camera.recvfrom(1500)
        except socket.timeout:
            raise AssertionError('a camera added by hand is never probed while discovery is off')
        assert packet, 'empty probe'
    assert SEARCH not in log(fixture), 'the controller searched the network without being asked'


def switched_on_and_off(fixture):
    answer = fixture.request({'camera_config': {'device_discovery': True}})
    assert answer['camera_config']['device_discovery'] is True, answer
    until(lambda: SEARCH in log(fixture), 20, 'discovery did not start after it was switched on')
    answer = fixture.request({'camera_config': {'device_discovery': False}})
    assert answer['camera_config']['device_discovery'] is False, answer
    until(lambda: 'Stopping async discovery' in log(fixture), 20, 'discovery did not stop after it was switched off')


run({'default': off_by_default, 'by-hand': added_by_hand, 'switch': switched_on_and_off}[sys.argv[2]])
print('PASS')
