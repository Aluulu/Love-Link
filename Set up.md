# Copy project to server

# Run the following to build the server as a docker container:
docker compose up -d --build

# On a local machine used to send a test message (on the same network or the server), run this:
python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt

# Send a test message
python3 scripts/listen.py \
    --base-url https://lovelink.robynlove.xyz \
    --device-id device_002
    
python3 scripts/send_message.py \
    --base-url https://lovelink.robynlove.xyz \
    --device-id device_001 \
    --recipient device_002 \
    --message "I miss you ❤️"

# Listen from a device
python3 scripts/listen.py \
--base-url https://lovelink.robynlove.xyz \
--device-id device_001 \
--auto-read
# Enter device secret after entering this

python3 scripts/listen.py \
--base-url https://lovelink.robynlove.xyz \
--device-id device_002 \
--auto-read
# Enter device secret after entering this
