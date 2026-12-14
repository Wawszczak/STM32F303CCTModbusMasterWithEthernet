# gwman: TFTP (dnsmasq, DNS and DHCP off) + syslog (syslog-ng) + web panel for the Modbus gateways.
# Run with host networking: TFTP answers from a new UDP port for every transfer.
FROM python:3.13-slim-trixie

RUN apt-get update \
 && apt-get install -y --no-install-recommends dnsmasq-base syslog-ng-core supervisor \
 && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY gwman ./gwman
COPY docker/syslog-ng.conf /etc/syslog-ng/syslog-ng.conf
COPY docker/supervisord.conf /etc/supervisor/supervisord.conf
COPY docker/entrypoint.sh /entrypoint.sh
RUN chmod +x /entrypoint.sh

ENV GWMAN_DATA=/data GWMAN_HTTP_PORT=8080 GWMAN_SYSLOG_PORT=514 \
    PYTHONUNBUFFERED=1
VOLUME /data
EXPOSE 8080/tcp 69/udp 514/udp
HEALTHCHECK --interval=60s --timeout=5s CMD python -c "import os, urllib.request; urllib.request.urlopen('http://127.0.0.1:%s/health' % os.environ.get('GWMAN_HTTP_PORT', '8080'), timeout=4)"
ENTRYPOINT ["/entrypoint.sh"]
