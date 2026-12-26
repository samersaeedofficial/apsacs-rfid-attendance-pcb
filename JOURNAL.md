---
title: "Smart Attendance System"
github: "https://github.com/samersaeedofficial/apsacs-rfid-attendance-pcb"
description: "This is Smart Attendance Hardware where students, teachers and even staff can tap their card or use fingerprint to mark their attendance and I am building specfily for my school beacuse currently my school working manully with paper work"
created_at: "2026-11-27"
total_time: "30h 42m"
---

# December 22, 2026: Catch-Up: 4-Layer ESP32 PCB, 3D Case & BOM Audit

I started the fabricate journal today and I done much of the work in the past few weeks, and now I realize that if I want an approval then I daily show up my work instead of all things at end.

So, At this time I completly Build PCB only and working on 3D case and I also find components and wrote in BOM file

Oh God, did I completely forget to tell you that what I am building, I am making an smart attendance hardware for schools and college from which students can tap their cards and make attendance because this hardware has rfid card reader which reads and mark the attendance and even teachers and staff can scan their fingerprint to mark their attendance.

This Hardware is directly connected to a web app named (**APSACS CONNECT**) which is a school management software and I am building that app since Dec, 2024, The purpose of building this app is to implement this app on my (**APSACS NMC**) school beacuse this school is working all thing manual which can be automated by hardwares and softwares so that's why I was build this web app, I have an idea that I can build an attendance hardware but I don't have any budget that's why I left it but when I search on google and I see that hackclub can give me enough budge to build this hardware So I can connect to my app and implement it. After Searching in Google then I register an account in hackclub at aprox 20 Nov 2026.

## Why I started This
There is only one purpose behind it and that my school is using paper work and registers for attendance but an hardware can do that work very smoothly and effectivly and after implementation of this hardware it will also give much features in this school management software like when a student enter on gate of school and tap their card then a notification automaticaly send on parent dashboard that your student enter at this time on the school gate, and we also add more features like these.

My School Management App (**APSACS CONNECT**):
I Build this app for Army Public School and College Campuses all around the Pakistan. My Goal is to solve the problems that every body is facing and make the life of every one is easiy.
Link: [https://apsacs.netlify.app/]

## 1. Starting With Schematic & Circuit Design
These are the chips and parts that I use
- ESP32-WROOM-32E:  
The Purpose of using this microcontroller is that this has it own build in wifi and bluetooth module which is helpful for this product when internet is through wireless, When this esp32 connect to internet then it can write any changes on database with queries.
- USB-C Port (CH340C):  
The Purpose of this component is for charging the cells and uploading the code on esp32
- TP4056 + 18650 UPS charging:  
Using these cells this hardware can operate without power.
- 3.3V LDO + MT3608 5V boost: 
- DS3231 RTC 
- W5500 Ethernet:  
The Purpose of this component is to connect the internet to this hardware with cable beacuse in case of schools where internet may slow from wireless so I also use wired from which the data can travel very fast, but this hardware also an important feature from which this hardware can store data offline and can sync when online using esp32.
- PN532:  
Using This RFID reader this hardware detect the tapped card unique id and mark the attendance of that student in database.
- R503:  
For as extra feature I also add a fingerprint sensor which can scan teachers and staff fingerprint and mark their attendance also.
- 16x2 I2C LCD:  
I select this display beacuse I build prototype of this product using breadboard and jumper wires and I use this 16x2 LCD Display which is so clean and perfect for schools. So I chosse this one.
- External Red/Green LEDs:  
These are those LEDs which shows the attendance status, the green led blinks when student tap their card for marking and red led blinks when a student tap a card which is already marked as present.
- Buzzer:  
I chosse buzzer for this hardware beacuse when student tap their card for attendance then for confirmation that your attendance is marked a buzzer sounds up. This is effective for those students that are blind (disabled students), that can't see the display.

## Issues that I face while building schemetric circuit design
I incounter many issues and errors while building schemetric circuit since this is my first hands on experience but I use Electric Rules Checker of Kicat (Since I am Building PCB in Kicat) from which I can see the exact root of that errors like Lose of Power connection, etc and fix it one my one.
I am using Kicat to make PCB design and schematic circuit design

> Hours: Approx 20+ hours for building this schematic circuit design beacuse this my first experience. 
Now I completly Build this Design

## 2. Routed 4-layer PCB
I set the size of 100 x 100 mm at first, and the reason for using this size is that an extra size can add more fees and also my hardware components can be easily fit on that size So that's why I use this size, And away from this I use 4 layers while building pcb one is for 3V and the other is for GND the purpose is that this hardware has many pins of GND and 3V So I decided to make an sperate layer which also help me to reduce the wiring problem
After sizing and setting layers I place all components in their correct place and then I use copper wire to link all components to each other 
And I also write text for every component pin So that after printing the pcb I can easily recoganize the pins.

I use JST-XH sockets for connecting external components like 16x2 LCD, RFID card reader, Ethernet module, etc and I use XH2.54 wires for connection which is much much practical then jumper wires.

Hours: Desiging this PCB require me only _5 hours_ beacuse all the components is already added and I can only place and link all components with each other using copper wires
I also face many issues and errors while building this pcb but using DRC I can recognaize the root of the error and fix it.
Now the PCB is completly Build.

## 3. Designed 3D enclosure, lid logo, and stand in Onshape
After Completing the PCB I then making the 3d box of this component firstly I make the floow and outer walls and lid and then I import the PCB and place on correct position then I cut the area for 16x2 LCD from the lid and make little holes for LEDs, and also make area for ethernet module with back side support, I add the srew M3 holes at the corner of lid for fitting the lid to the Main box So that lid can be open and close. Then I am building the bottom side of this 3d box where this design helps to mount at the wall of gate. I also added srew holes to the bottom of lid where rfid reader can place and I mao and size all the areas of every component where the component is placed and design accoundingly.

![](https://fabricate.hackclub-assets.com/a2aedcf38e1898162c012fede941e02bdbadc2549b9a0130082079d0f547b84b/image-png/Screenshot%20From%202026-12-22%2018-47-20.png)
![](https://fabricate.hackclub-assets.com/689894e0ff6a2f96a741fb345bb8dca6fba876b4f5ebd84b7fda08dd305b9112/image-png/Screenshot%20From%202026-12-22%2022-40-16.png)
![](https://fabricate.hackclub-assets.com/81f27d27fe23085a0ea3c8fce3a62e63887be787c82be9273b8a4863227d87a0/image-png/Screenshot%20From%202026-12-22%2022-41-05.png)
![](https://fabricate.hackclub-assets.com/dcdca442c39779284b0595baa3c36f3264104f27e12a43e90cb8efacd0fcb155/image-png/Screenshot%20From%202026-12-22%2022-41-39.png)

**Total time spent: 24h**

# December 23, 2026: Change of R503 Sensor to R503 Pro

Today, when I am making a plan for database design and a plan where to teacher and staff save their id of fingerprint then after searching I found out that R503 sensor only store raw formate data of every fingerprint in its memory then I shocked beacuse it can save up to only 200 which is not suitable for my school so I search and find out the new version or R503 with is R503 Pro and I added this component in my BOM

![](https://fabricate.hackclub-assets.com/d8af3520164ba442f6facfce3a4a6ca4c9bd613fd3412f22174e86b07db0c282/image-jpeg/images.jpeg)

**Total time spent: 30m**

# December 23, 2026: LATEST VERSION OF 3D DESIGN

Today I am working on the bottom design of this 3d box and it perfect so that it can be mount on any wall and also when using at any flat place then instead of placing it flat to the table, this box can lift it self by back side stand which is auto fold and auto close when placing on wall.

![](https://fabricate.hackclub-assets.com/53f99811949dd13bb6c1dfa4095c75c55f3a3cb22ac8f623bdabecd43d00d354/image-png/Screenshot%20From%202026-12-23%2015-27-30.png)
![](https://fabricate.hackclub-assets.com/073b80231998393e0f43d13777a1a0b283e81b0c08b3072a24381d6fa87baced/image-png/Screenshot%20From%202026-12-23%2015-27-48.png)
![](https://fabricate.hackclub-assets.com/97f45750375013b5ed39ce79dbe55dcd6be34a9afc2dd4ad9863e24b808ee46b/image-png/Screenshot%20From%202026-12-23%2015-28-12.png)

**Total time spent: 2h 30m**

# December 23, 2026: Stand is Created for 3D Design

Now after 1 hour work I created the stand of this 3D Box from which now box can lift it self on a flat surface like table but when we want to attach this box on wall then it easily fold out on the bottom of the box.

![](https://fabricate.hackclub-assets.com/9b0166590fcebca25523f22f9f72f7a97aa7cf1a97fdaa65db1557995bc1d901/image-png/Screenshot%20From%202026-12-23%2016-53-50.png)
![](https://fabricate.hackclub-assets.com/a35e9d4775d16b8b7a9d4a5f229c1f2ee5525622c781b9297a55866a974ed22c/image-png/Screenshot%20From%202026-12-23%2016-53-56.png)
![](https://fabricate.hackclub-assets.com/d16d4c8d001672e28a33de59d211412b6b9a9954cef626a6645c3dfa4617776a/image-png/Screenshot%20From%202026-12-23%2016-54-47.png)
![](https://fabricate.hackclub-assets.com/501ef8e56620e6436b723926fdaf7b28f1b0a19ace7a86007b265ab3924bfb00/image-png/Screenshot%20From%202026-12-23%2016-57-44.png)
![](https://fabricate.hackclub-assets.com/b8abf00ca71cdb79b1db278009cf49374bff98b2491194eb106daebac0d88b6f/image-png/Screenshot%20From%202026-12-23%2016-58-01.png)

**Total time spent: 1h**

# December 23, 2026: Hinge Pin Design

I made a little hinge pin for setting stand to the main Box, this is the second options if and only if the M3 screws can't fit or any issues with these M3 screws then I use this for setting.

![](https://fabricate.hackclub-assets.com/dc43af8146b39dc399592258718f5f46ea0f3c7a65c8db8253a00a1231594a80/image-png/Screenshot%20From%202026-12-23%2017-58-09.png)
![](https://fabricate.hackclub-assets.com/b537fc3f6a06ab1ae64090487022f0eaa2a630c7fa50a816ac6eaf136fcf85ab/image-png/Screenshot%20From%202026-12-23%2017-58-21.png)
![](https://fabricate.hackclub-assets.com/248246e9b3e1e33b2acf0970990ed2a252d5a489d1857b8b1281217f535b01eb/image-png/Screenshot%20From%202026-12-23%2017-58-32.png)

**Total time spent: 24m**

# December 23, 2026: L Shape Added to the Bottom of 3D Design

I add L shape for locking the box to the wall plate, this is not for lifting, it's only for locaking through screw, beacuse at the top of the plate I made a slope where this box stuck on the slope and I lock it to the bottom so accidently it not be fall down

![](https://fabricate.hackclub-assets.com/0a6e9d2666ed5733db446c7801fc8176541fe71070ebd3183036a0879097cfd0/image-png/Screenshot%20From%202026-12-24%2011-12-54.png)
![](https://fabricate.hackclub-assets.com/a214243fa5c2e8295495780e6d28644ff569bf8026405d7387f7234ff68a9616/image-png/Screenshot%20From%202026-12-24%2011-13-24.png)
![](https://fabricate.hackclub-assets.com/82e77dba587891075c0812b2b93b533862f8a50e515a6e952c547e2eb6d09af5/image-png/Screenshot%20From%202026-12-24%2011-13-47.png)

**Total time spent: 2h**

# December 25, 2026: Checking 3D Design Price on JLC3DP

After Making full 3D Design of the box, now the box is ready for ordering then I order it on JLC3DP beacuse this give me high quality product with cheaper So when I upload all the STL files exported from onshape, then I selected Nylon beacuse this is better for my box because I want to tite screws, implement on the gate of school, use hot glue, and choose a material which is temperature resistent and don't crack by screw as Resin, So that's why I chosse Nylon

![](https://fabricate.hackclub-assets.com/041c487850c2a431d8e48fc985278c196c1a8ee85c9b449c4dbb2b308caf0dc2/image-png/Screenshot%20From%202026-12-27%2000-10-05.png)
![](https://fabricate.hackclub-assets.com/5ecdb16bfcef2a314d44662816630bd0fae2dd18f00d1fb67df3c8095c38ae33/image-png/Screenshot%20From%202026-12-27%2000-10-14.png)

**Total time spent: 18m**
