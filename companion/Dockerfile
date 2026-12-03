FROM mcr.microsoft.com/playwright/python:v1.49.0-noble

WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
COPY server.py .

ENV PRODIGY_PORT=8765
EXPOSE 8765

CMD ["python", "server.py"]
