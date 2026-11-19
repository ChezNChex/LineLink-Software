FROM python:3.12-alpine

# Same uid as the Grafana container so both can use the shared SQLite volume.
RUN adduser -D -u 472 linelink && mkdir /data && chown linelink /data
WORKDIR /app
COPY gateway.py admin.html ./
USER linelink
VOLUME /data
EXPOSE 8080
HEALTHCHECK --interval=30s --timeout=5s CMD wget -qO- http://127.0.0.1:8080/healthz || exit 1
CMD ["python3", "-u", "gateway.py"]
