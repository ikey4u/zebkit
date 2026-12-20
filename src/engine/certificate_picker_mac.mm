// The client certificate picker as a sheet (certificate_picker.h), on macOS.

#import <Cocoa/Cocoa.h>

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/functional/bind.h"
#include "base/strings/sys_string_conversions.h"
#include "content/public/browser/web_contents.h"
#include "zebkit/engine/certificate_picker.h"
#include "zebkit/engine/engine.h"

namespace zebkit {

base::OnceClosure ShowCertificatePicker(content::WebContents* contents, const std::u16string& host,
                                        const std::vector<std::u16string>& names, CertificateAnswer& answer) {
  if (HasNoDisplay(contents) || names.empty())
    return base::OnceClosure();
  NSWindow* window = contents->GetTopLevelNativeWindow().GetNativeNSWindow();
  NSAlert* alert = [[NSAlert alloc] init];
  alert.messageText = @"Choose a certificate";
  alert.informativeText = base::SysUTF16ToNSString(host + u" asks for a certificate.");
  [alert addButtonWithTitle:@"OK"];
  [alert addButtonWithTitle:@"Cancel"];
  NSPopUpButton* list = [[NSPopUpButton alloc] initWithFrame:NSMakeRect(0, 0, 300, 26) pullsDown:NO];
  for (const std::u16string& name : names)
    [list addItemWithTitle:base::SysUTF16ToNSString(name)];
  alert.accessoryView = list;
  auto shared = std::make_shared<CertificateAnswer>(std::move(answer));
  return PresentMacAlert(
      alert, window,
      base::BindOnce(^(NSModalResponse response) {
        if (!*shared)
          return;
        if (response == NSAlertFirstButtonReturn && list.indexOfSelectedItem >= 0) {
          std::move(*shared).Run(static_cast<size_t>(list.indexOfSelectedItem));
        } else {
          std::move(*shared).Run(std::nullopt);
        }
      }));
}

}  // namespace zebkit
