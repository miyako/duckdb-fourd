//%attributes = {"invisible":true}
// Headless SQL server for the duckdb-fourd test suite: fills the tables with
// data that is the same every time, then serves until killed. The extension
// itself cannot write.
var $row : Object
var $picture : Picture
var $svg; $cities; $words : Text
var $blob : Blob
var $k; $n; $pick : Integer
var $seed : Real
var $names; $towns; $texts; $reals; $bigs : Collection

$svg:=DOM Create XML Ref("svg"; "http://www.w3.org/2000/svg")
DOM SET XML ATTRIBUTE($svg; "width"; 8; "height"; 8)
SVG EXPORT TO PICTURE($svg; $picture; Own XML data source)
CONVERT PICTURE($picture; ".png")

$row:=ds.Types.new()
$row.label:="seed"
$row.photo:=$picture
$row.extra:={rank: 1; name: "seed"}
$row.save()

// Values: 1 ordinary, 2 extreme, 3 empty but not NULL, 4 NULL
$row:=ds.Values.new()
$row.id:=1
$row.uid:="0123456789ABCDEF0123456789ABCDEF"
$row.flag:=True
$row.small:=-5
$row.long:=100000
$row.big:=5000000000
$row.amount:=0.1
$row.day:=!2024-02-29!
$row.clock:=?08:30:15?
$row.label:="it's [bracketed]"
$row.body:="grüße 日本語 "+Char(0xD83D)+Char(0xDE00)
SET BLOB SIZE($blob; 3)
$blob{0}:=0x00
$blob{1}:=0xFF
$blob{2}:=0x10
$row.data:=$blob
$row.photo:=$picture
$row.extra:={rank: 1; name: "é\"\\"; list: [1; Null; True]}
$row.save()

$row:=ds.Values.new()
$row.id:=2
$row.uid:="FFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF"
$row.flag:=False
$row.small:=32767
$row.long:=-2147483647
$row.big:=9007199254740991
$row.amount:=1.7e308
$row.day:=!9999-12-31!
$row.clock:=Time(180000)  // 50 hours
$row.label:="a"*255
$row.body:="lone "+Char(0xD83D)+" surrogate"
SET BLOB SIZE($blob; 1048576; 0x7F)
$row.data:=$blob
$row.extra:={long: "x"*5000}
$row.save()

CREATE RECORD([Values])
[Values]id:=3
[Values]flag:=False
[Values]small:=0
[Values]long:=0
[Values]big:=0
[Values]amount:=0
[Values]day:=!00-00-00!
[Values]clock:=?00:00:00?
[Values]label:=""
[Values]body:=""
SET BLOB SIZE([Values]data; 0)
SAVE RECORD([Values])
UNLOAD RECORD([Values])

$row:=ds.Values.new()
$row.id:=4
$row.save()

$names:=["Ada"; "Björn"; "Chloé"; "Daichi"; "Eve"]
$towns:=["Paris"; "Oslo"; "Paris"; "Tokyo"; "Oslo"]
For ($k; 1; 5)
	$row:=ds.Customers.new()
	$row.customer_id:=$k
	$row.name:=$names[$k-1]
	$row.city:=$towns[$k-1]
	$row.save()
End for
For ($k; 1; 200)
	$row:=ds.Orders.new()
	$row.order_id:=$k
	$row.customer_id:=($k%5)+1
	$row["order date"]:=Add to date(!2024-01-01!; 0; 0; $k)
	$row.total:=$k*1.25
	$row.save()
End for

// Numbers: few different values, so that random filters find something
$texts:=["abc"; "ABC"; "àbc"; "a@c"; ""; "abc "; "z'z"; "日本"; "straße"; "strasse"]
$reals:=[0; 0.1; 0.10000000000000002; -0.5; 0.0000001; 0.0000002; 1000000.5; 123456789012.5; 1e300; 2.5; -1e-300; 3]
$bigs:=[0; 1; -1; 9007199254740991; -9007199254740991; 4294967296; 77]
$seed:=12345
For ($k; 1; 5000)
	$row:=ds.Numbers.new()
	$row.id:=$k
	For ($n; 1; 8)
		$seed:=Mod($seed*48271; 2147483647)
		$pick:=Int($seed/7)
		If (Mod($seed; 7)#0)
			Case of
				: ($n=1)
					$row.i:=($pick%41)-20
				: ($n=2)
					$row.s:=($pick%21)-10
				: ($n=3)
					$row.h:=$bigs[$pick%$bigs.length]
				: ($n=4)
					$row.r:=$reals[$pick%$reals.length]
				: ($n=5)
					$row.b:=(($pick%2)=0)
				: ($n=6)
					$row.d:=Add to date(!2024-02-20!; 0; 0; $pick%20)
				: ($n=7)
					$row.c:=$texts[$pick%$texts.length]
				: ($n=8)
					$row.t:=Time($pick%100000)
			End case
		End if
	End for
	$row.save()
End for
For ($k; 5001; 5003)
	$row:=ds.Numbers.new()
	$row.id:=$k
	$row.r:=Choose($k-5001; 1/0; -1/0; Square root(-1))
	$row.save()
End for
Begin SQL
	UPDATE Numbers SET d = '2024-02-29 10:00:00' WHERE i = 7;
	UPDATE Numbers SET h = 9007199254740993 WHERE i = 8;
	UPDATE Numbers SET h = 9223372036854775807 WHERE i = 9;
	UPDATE Numbers SET h = -9223372036854775807 WHERE i = 10;
	CREATE TABLE [odd name] ([order date] TIMESTAMP, [select] INT32, [naïve "q"] VARCHAR(20));
	INSERT INTO [odd name] ([order date], [select], [naïve "q"]) VALUES ('2024-05-06', 7, 'seven');
	CREATE TABLE Nothing (id INT32, label VARCHAR(20));
	CREATE VIEW PARIS AS SELECT customer_id AS customer_id, name AS name FROM Customers WHERE city = 'Paris';
End SQL
// Empty dates, which SQL cannot write
QUERY([Numbers]; [Numbers]i=11)
APPLY TO SELECTION([Numbers]; [Numbers]d:=!00-00-00!)
UNLOAD RECORD([Numbers])

START SQL SERVER
LOG EVENT(Into system standard outputs; "fixture: sql server ok="+String(OK)+"\n")
While (True)
	DELAY PROCESS(Current process; 60)
End while
