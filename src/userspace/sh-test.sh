# sh-test.sh -- quoting, lists and redirection in the ring-3 shell.  Run by
# shell-smoke.sh with /apps/sh.elf; exits with the number of the check that fails.

X='a b'
[ "$X" = 'a b' ] || exit 1
[ '$X' = "\$X" ] || exit 2
[ "it's; x && y | z > w" = 'it'"'"'s; x && y | z > w' ] || exit 3
echo 'one; two' > /tmp/sht1
echo "one; two" | cat > /tmp/sht2
cmp /tmp/sht1 /tmp/sht2 || exit 4
false; [ $? -eq 1 ] || exit 5
false || [ $? -eq 1 ] || exit 6
Y='> /tmp/sht-not-here'
echo $Y > /tmp/sht3
[ -z "" ] && [ -n "$Y" ] || exit 7

# > without spaces, 2>&1, and words that keep their spaces and wildcards
/apps/sh.elf -c 'nosuchcommand1' >/tmp/sht4 2>&1
/apps/sh.elf -c 'nosuchcommand1' > /tmp/sht5 2>&1
cmp /tmp/sht4 /tmp/sht5 || exit 8
/apps/sh.elf -c "[ '*' = \"*\" ]" || exit 9
/apps/sh.elf -c 'exit 7; exit 8' ; [ $? -eq 7 ] || exit 10

# exit inside a block leaves the script; conditions in a branch not taken don't run
/apps/sh.elf -c 'if true; then exit 3; fi; exit 4'
[ $? -eq 3 ] || exit 11
if false; then if echo x > /tmp/sht6; then true; fi; fi
cat /tmp/sht6 2>/tmp/sht7 && exit 12
N=0
for w in 'x y' z; do if [ "$w" = 'x y' ]; then N=1$N; fi; if [ "$w" = z ]; then N=2$N; fi; done
[ $N -eq 210 ] || exit 13
/apps/sh.elf -c 'echo a # b; exit 9' && /apps/sh.elf -c 'exit 0' || exit 14

# read from a file and a pipe; at the end of the file it fails
echo 'first line' > /tmp/sht7
read L < /tmp/sht7 || exit 17
[ "$L" = 'first line' ] || exit 18
> /tmp/sht7
read L < /tmp/sht7 && exit 19
[ -z "$L" ] || exit 20
cd /tmp && pwd > /tmp/sht7 && read L < /tmp/sht7
[ "$L" = /tmp ] || exit 21
read L < /tmp/sht-not-here && exit 22

# hash more than fits in one read (128 KiB)
echo 1234567890123456789012345678901234567890123456789012345678901234 > /tmp/sht8
for i in 1 2 3 4 5 6 7 8 9 10 11; do cat /tmp/sht8 /tmp/sht8 > /tmp/sht9; cat /tmp/sht9 > /tmp/sht8; done
cat /tmp/sht8 | md5 > /tmp/sht9
echo 'aa362988506d1695aabdf1d6991ce2a8  -' > /tmp/sht7
cmp /tmp/sht7 /tmp/sht9 || exit 15
cat /tmp/sht8 | sha256 > /tmp/sht9
echo 'c8933f15522220dc39d1d0c19dcc411c7e3b7e236124ed70766a7b14d8d263ce  -' > /tmp/sht7
cmp /tmp/sht7 /tmp/sht9 || exit 16
exit 0
