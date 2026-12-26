# sshd-test.sh -- the SSH server and client against each other over loopback.  Run
# by shell-smoke.sh with /apps/sh.elf; exits with the number of the check that fails.

KEY=/root/.sshd-test-key
PIDFILE=/root/.sshd-test.pid

sshd -P $PIDFILE -p 127.0.0.1:2022 || exit 1

# A password login is that user, with their limits, and keeps the exit status.
export DROPBEAR_PASSWORD=user
ssh -y -y -p 2022 user@127.0.0.1 'whoami; pwd; echo $HOME $USER' > /tmp/sshd1 || exit 2
echo user > /tmp/sshd2
echo /home/user >> /tmp/sshd2
echo /home/user user >> /tmp/sshd2
cmp /tmp/sshd1 /tmp/sshd2 || exit 3
ssh -y -y -p 2022 user@127.0.0.1 'exit 7'
[ $? -eq 7 ] || exit 4
ssh -y -y -p 2022 user@127.0.0.1 'cat /root/.sshd_ed25519_key' > /tmp/sshd1 && exit 5
cat /root/.sshd_ed25519_key > /tmp/sshd1 || exit 6

# What must not get in: a wrong password, a stranger, root with its password.
export DROPBEAR_PASSWORD=wrong
ssh -y -y -p 2022 user@127.0.0.1 true && exit 7
export DROPBEAR_PASSWORD=user
ssh -y -y -p 2022 nobody@127.0.0.1 true && exit 8
export DROPBEAR_PASSWORD=root
ssh -y -y -p 2022 root@127.0.0.1 true && exit 9
unset DROPBEAR_PASSWORD

# root gets in with a key.
sshkey -t ed25519 -f $KEY > /tmp/sshd1 || exit 10
mkdir /root/.ssh
cp $KEY.pub /root/.ssh/authorized_keys || exit 11
ssh -y -p 2022 -i $KEY root@127.0.0.1 whoami > /tmp/sshd1 || exit 12
echo root > /tmp/sshd2
cmp /tmp/sshd1 /tmp/sshd2 || exit 13

# A file there and back.  The login above saved the host's key.
scp -P 2022 -i $KEY /apps/sh.elf root@127.0.0.1:/tmp/sshd3 || exit 14
scp -P 2022 -i $KEY root@127.0.0.1:/tmp/sshd3 /tmp/sshd4 || exit 15
cmp /apps/sh.elf /tmp/sshd4 || exit 16

read PID < $PIDFILE
kill $PID || exit 17
sleep 1
ssh -y -y -p 2022 -i $KEY root@127.0.0.1 true && exit 18
rm /root/.ssh/authorized_keys /root/.ssh/known_hosts $KEY $KEY.pub /tmp/sshd1 /tmp/sshd2 /tmp/sshd3 /tmp/sshd4
exit 0
