#!/bin/bash
# open-nxlink-port.sh [subnet]: lets the Switch connect back to nxlink -s (TCP 28771)
# through ufw, from the local subnet only. Run once: sudo switch/open-nxlink-port.sh
set -eu
subnet=${1:-10.0.0.0/24}
ufw allow from "$subnet" to any port 28771 proto tcp comment 'nxlink stdio'
ufw status | grep 28771
