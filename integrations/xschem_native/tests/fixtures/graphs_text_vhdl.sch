v {xschem version=3.4.5 file_version=1.2}
G {
Y <= not (not A)  after delay ;}
K {}
V {}
S {}
E {}
B 2 0 900 400 1000 {flags=image image=foo.png}
B 2 0 -400 400 -200 {flags=graph
y1=0
y2=2
node="out
in"
color="4 5"}
B 2 500 -400 800 -100 {flags=graph y1=-1 y2=1 node=a color=4}
B 2 0 100 400 300 {flags=graph  y1 = 0 y2 = 1.6 color=4 color=5 node="v(b)"}
T {Hello} 0 0 0 0 0.8 0.8 {layer=11 font=Monospace}
T {Big} 0 100 0 0 1.5 1.5 {}
T {Zero} 0 200 0 0 0 0 {}
T {Negative} 0 300 0 0 -0.4 -0.4 {}
