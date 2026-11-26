# WorkbenchKit starter application

This template links only Qt and the installed WorkbenchKit package. It does not
include CTStudio sources or image/device code. Set a unique organization and
application ID before using it for a new product.

```powershell
cmake -S templates/workbench-app -B out/build/workbench-notes `
  -DCMAKE_PREFIX_PATH="C:/Qt/6.11.0/msvc2022_64;out/install-workbench"
cmake --build out/build/workbench-notes
```

`WorkbenchNotes --smoke` opens a document and saves the application's layout.
`WorkbenchNotes --screenshot <absolute-output.png>` renders one preview frame
for UI acceptance and exits.
For a normal launch, make the installed WorkbenchKit `bin` and Qt `bin`
directories available on `PATH`, or copy their runtime DLLs beside the app.
