// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <QAbstractItemView>
#include <QApplication>
#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QEventLoop>
#include <QGridLayout>
#include <QGraphicsView>
#include <QGroupBox>
#include <QLabel>
#include <QLayout>
#include <QLineEdit>
#include <QListView>
#include <QListWidget>
#include <QLocale>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QProgressDialog>
#include <QPushButton>
#include <QRadioButton>
#include <QRegularExpression>
#include <QScrollArea>
#include <QSlider>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTabWidget>
#include <QTimer>
#include <QTextDocumentFragment>
#include <QTextEdit>
#include <QToolButton>
#include <QTreeView>

#include "common/logging.h"
#include "yuzu/home/dialog_pages.h"
#include "yuzu/home/home_view.h"

namespace {
using Row = HomeView::Row;

QString L(const char* english, const char* french) {
    const bool in_french = QLocale{}.language() == QLocale::French;
    return QString::fromUtf8(in_french ? french : english);
}

/// Without the marks of a window: "&Name:" is "Name".
QString Plain(QString text) {
    if (Qt::mightBeRichText(text)) {
        text = QTextDocumentFragment::fromHtml(text).toPlainText();
    }
    text.remove(QRegularExpression{QStringLiteral("&(?=\\S)")});
    text = text.simplified();
    while (text.endsWith(QLatin1Char{':'}) || text.endsWith(QLatin1Char{' '})) {
        text.chop(1);
    }
    return text;
}

/// The help of a control, short enough for its line.
QString Help(const QWidget* widget) {
    QString text = widget->toolTip();
    if (Qt::mightBeRichText(text)) {
        text = QTextDocumentFragment::fromHtml(text).toPlainText();
    }
    text = text.trimmed();
    if (text.size() > 170) {
        const qsizetype line = text.indexOf(QLatin1Char{'\n'});
        const qsizetype stop = text.indexOf(QStringLiteral(". "));
        const qsizetype end = line > 0 && (stop < 0 || line < stop) ? line : stop + 1;
        text = end > 0 && end <= 240 ? text.left(end) : text.left(167) + QStringLiteral("…");
    }
    return text.simplified();
}

/// Taken off by the window itself. One never shown yet is not: it is only not there yet.
bool Off(const QWidget* widget) {
    return widget->testAttribute(Qt::WA_WState_Hidden) &&
           widget->testAttribute(Qt::WA_WState_ExplicitShowHide);
}

struct Finder {
    HomeView* view;
    QDialog* dialog;
    std::vector<Row> rows;
    QString name;       ///< Of the label before a control
    bool after_level{}; ///< The next label may be the figure of the level before it
    bool whole{};       ///< A small window: its texts, its progress and its buttons too

    void Add(Row row, const QWidget* control) {
        if (row.title.isEmpty()) {
            row.title = !name.isEmpty() ? name : Plain(control->accessibleName());
            if (!name.isEmpty() && name.size() < 60 && !rows.empty() && rows.back().note) {
                rows.pop_back(); // Its text is now the name of this line
            }
        }
        if (row.title.isEmpty() && !rows.empty() && rows.back().check >= 0) {
            row.title = rows.back().title; // What the switch before it turns on
        }
        if (row.title.contains(QLatin1Char{'_'}) && !row.title.contains(QLatin1Char{' '})) {
            return; // A setting with no name for people
        }
        if (row.title.isEmpty()) {
            row.title = L("Setting", "Réglage");
        }
        if (row.detail.isEmpty()) {
            row.detail = Help(control);
        }
        if (row.detail == row.title || row.detail == row.value) {
            row.detail.clear();
        }
        row.off = !control->isEnabledTo(dialog);
        rows.push_back(std::move(row));
        name.clear();
        after_level = false;
    }

    void Heading(const QString& title) {
        if (!title.isEmpty()) {
            rows.push_back({.title = title, .heading = true});
        }
    }

    void Look(QLayout* layout) {
        if (auto* const grid = qobject_cast<QGridLayout*>(layout)) {
            // Line by line, as it is read: the items come in the order they were put in.
            std::vector<std::tuple<int, int, QLayoutItem*>> items;
            for (int i = 0; i < grid->count(); ++i) {
                int line = 0, column = 0, lines = 0, columns = 0;
                grid->getItemPosition(i, &line, &column, &lines, &columns);
                items.emplace_back(line, column, grid->itemAt(i));
            }
            std::ranges::stable_sort(items, {}, [](const auto& item) {
                return std::pair{std::get<0>(item), std::get<1>(item)};
            });
            for (const auto& [line, column, item] : items) {
                if (item->widget() != nullptr) {
                    Look(item->widget());
                } else if (item->layout() != nullptr) {
                    Look(item->layout());
                }
            }
            return;
        }
        for (int i = 0; i < layout->count(); ++i) {
            QLayoutItem* const item = layout->itemAt(i);
            if (item->widget() != nullptr) {
                Look(item->widget());
            } else if (item->layout() != nullptr) {
                Look(item->layout());
            }
        }
    }

    void Choice(QComboBox* box) {
        const auto pick = [box](int index) {
            box->setCurrentIndex(index);
            emit box->activated(index);
        };
        Row row{.value = box->currentText()};
        row.step = [box, pick](int by) {
            if (box->count() > 0) {
                pick((box->currentIndex() + by + box->count()) % box->count());
            }
        };
        if (box->count() > 3 || box->isEditable()) { // All of them on a page, rather than one after the other
            const QString title = !name.isEmpty() ? name : Plain(box->accessibleName());
            row.act = [view = view, box = QPointer{box}, pick, title] {
                HomeView::Page page{.title = title};
                page.row = std::max(box->currentIndex(), 0);
                page.rows = [view, box, pick, title] {
                    std::vector<Row> all;
                    for (int i = 0; box && i < box->count(); ++i) {
                        all.push_back({.title = box->itemText(i),
                                       .value = i == box->currentIndex() ? QStringLiteral("✓")
                                                                         : QString{},
                                       .act = [view, pick, i] {
                                           pick(i);
                                           view->ClosePage();
                                       }});
                    }
                    if (box && box->isEditable()) {
                        all.push_back({.title = L("Another value…", "Une autre valeur…"),
                                       .value = box->currentText(),
                                       .act = [view, box, title] {
                                           view->AskText(title, box->currentText(), 260,
                                                         [box](const QString& text) {
                                                             if (box) {
                                                                 box->setEditText(text);
                                                             }
                                                         });
                                       }});
                    }
                    return all;
                };
                view->Open(std::move(page));
            };
        }
        Add(std::move(row), box);
    }

    void Text(QLineEdit* line) {
        const bool secret = line->echoMode() != QLineEdit::Normal ||
                            name.contains(QStringLiteral("token"), Qt::CaseInsensitive) ||
                            name.contains(QStringLiteral("jeton"), Qt::CaseInsensitive);
        const QString title = name;
        Row row{.value = secret && !line->text().isEmpty() ? QStringLiteral("••••") : line->text()};
        row.off = line->isReadOnly();
        row.act = [view = view, line, title] {
            view->AskText(title, line->text(), std::min(line->maxLength(), 260),
                          [line = QPointer{line}](const QString& text) {
                              if (line) {
                                  line->setText(text);
                                  emit line->textEdited(text);
                                  emit line->editingFinished();
                              }
                          });
        };
        Add(std::move(row), line);
    }

    /// The lines of a list, a tree or a table: to turn on, or to choose for the buttons next to it.
    void Items(QAbstractItemView* list, const QModelIndex& parent) {
        const QAbstractItemModel* const model = list->model();
        auto* const tree = qobject_cast<QTreeView*>(list);
        auto* const plain = qobject_cast<QListView*>(list);
        const int count = std::min(model->rowCount(parent), 500);
        for (int i = 0; i < count; ++i) {
            const QModelIndex index = model->index(i, 0, parent);
            if ((tree != nullptr && tree->isRowHidden(i, parent)) ||
                (plain != nullptr && plain->isRowHidden(i))) {
                continue;
            }
            const QString title = Plain(index.data().toString());
            const Qt::ItemFlags flags = model->flags(index);
            const bool parent_of_others = model->rowCount(index) > 0;
            QStringList values;
            for (int column = 1; column < model->columnCount(parent); ++column) {
                if (tree != nullptr && tree->isColumnHidden(column)) {
                    continue;
                }
                const QString text = Plain(index.siblingAtColumn(column).data().toString());
                if (!text.isEmpty()) {
                    values << text;
                }
            }
            if (parent_of_others && (flags & Qt::ItemIsUserCheckable) == 0) {
                Heading(title);
            } else if (!title.isEmpty() || !values.isEmpty()) {
                Row row{.title = title.isEmpty() ? values.takeFirst() : title,
                        .detail = index.data(Qt::ToolTipRole).toString().simplified().left(170),
                        .value = values.join(QStringLiteral(" · "))};
                if (row.detail == row.title) {
                    row.detail.clear();
                }
                const QPointer<QAbstractItemView> at{list};
                const QPersistentModelIndex kept{index};
                if ((flags & Qt::ItemIsUserCheckable) != 0) {
                    const auto now = static_cast<Qt::CheckState>(
                        index.data(Qt::CheckStateRole).toInt());
                    row.check = now == Qt::Checked ? 1 : 0;
                    row.step = [at, kept, now](int) {
                        if (at && kept.isValid()) {
                            at->model()->setData(kept, now == Qt::Checked ? Qt::Unchecked
                                                                          : Qt::Checked,
                                                 Qt::CheckStateRole);
                        }
                    };
                } else if ((flags & Qt::ItemIsSelectable) != 0) {
                    if (list->selectionModel()->isSelected(index)) {
                        row.value = (row.value.isEmpty() ? QString{} : row.value + QLatin1Char{' '}) +
                                    QStringLiteral("✓");
                    }
                    row.act = [at, kept] {
                        if (!at || !kept.isValid()) {
                            return;
                        }
                        const bool many =
                            at->selectionMode() == QAbstractItemView::MultiSelection ||
                            at->selectionMode() == QAbstractItemView::ExtendedSelection;
                        at->selectionModel()->setCurrentIndex(
                            kept, (many ? QItemSelectionModel::Toggle
                                        : QItemSelectionModel::ClearAndSelect) |
                                      QItemSelectionModel::Rows);
                        emit at->clicked(kept);
                    };
                }
                row.off = (flags & Qt::ItemIsEnabled) == 0 || !list->isEnabledTo(dialog);
                rows.push_back(std::move(row));
            }
            if (parent_of_others) {
                Items(list, index);
            }
        }
    }

    void Look(QWidget* widget) {
        if (Off(widget)) {
            return;
        }
        if (auto* const box = qobject_cast<QDialogButtonBox*>(widget)) {
            if (whole) {
                auto buttons = box->buttons(); // The one that goes on first
                std::ranges::stable_partition(buttons, [box](QAbstractButton* button) {
                    const auto role = box->buttonRole(button);
                    return role == QDialogButtonBox::AcceptRole || role == QDialogButtonBox::YesRole;
                });
                for (QAbstractButton* const button : buttons) {
                    if (!Off(button)) {
                        name.clear();
                        Add({.title = Plain(button->text()),
                             .detail = QStringLiteral(" "),
                             .act = [button = QPointer{button}] {
                                 if (button) {
                                     button->click();
                                 }
                             },
                             .main = box->buttonRole(button) == QDialogButtonBox::AcceptRole},
                            button);
                        rows.back().detail.clear();
                    }
                }
            }
            return;
        }
        if (auto* const bar = qobject_cast<QProgressBar*>(widget); bar != nullptr && whole) {
            const int from = bar->minimum(), to = std::max(bar->maximum(), from + 1);
            const double level = static_cast<double>(bar->value() - from) / (to - from);
            Row row{.title = L("Progress", "Avancement"),
                    .value = QStringLiteral("%1 %").arg(std::lround(level * 100))};
            row.level = level;
            name.clear();
            Add(std::move(row), bar);
            return;
        }
        if (auto* const label = qobject_cast<QLabel*>(widget)) {
            if (whole) {
                QString text = label->text();
                if (Qt::mightBeRichText(text)) {
                    text = QTextDocumentFragment::fromHtml(text).toPlainText();
                }
                if (!text.trimmed().isEmpty()) {
                    rows.push_back({.title = text.trimmed(), .heading = true, .note = true});
                    name = Plain(text);
                }
                return;
            }
            const QString text = Plain(label->text());
            if (after_level && text.size() < 16 && !rows.empty()) {
                rows.back().value = text;
                after_level = false;
            } else if (!text.isEmpty()) {
                name = text;
            }
        } else if (auto* const check = qobject_cast<QCheckBox*>(widget)) {
            Add({.title = Plain(check->text()),
                 .step = [check](int) { check->click(); },
                 .check = check->isChecked() ? 1 : 0},
                check);
        } else if (auto* const radio = qobject_cast<QRadioButton*>(widget)) {
            Add({.title = Plain(radio->text()),
                 .act = [radio] { radio->click(); },
                 .check = radio->isChecked() ? 1 : 0},
                radio);
        } else if (auto* const box = qobject_cast<QComboBox*>(widget)) {
            Choice(box);
        } else if (auto* const slider = qobject_cast<QSlider*>(widget)) {
            const int from = slider->minimum(), to = std::max(slider->maximum(), from + 1);
            const double level = static_cast<double>(slider->value() - from) / (to - from);
            Row row{.value = QString::number(slider->value())};
            row.step = [slider, from, to](int by) {
                const int step = std::max({slider->singleStep(), (to - from) / 40, 1});
                slider->setValue(slider->value() + (slider->invertedAppearance() ? -by : by) * step);
            };
            row.level = slider->invertedAppearance() ? 1 - level : level;
            Add(std::move(row), slider);
            after_level = true;
        } else if (auto* const spin = qobject_cast<QAbstractSpinBox*>(widget)) {
            Add({.value = spin->text(), .step = [spin](int by) { spin->stepBy(by); }}, spin);
        } else if (auto* const line = qobject_cast<QLineEdit*>(widget)) {
            Text(line);
        } else if (auto* const button = qobject_cast<QAbstractButton*>(widget)) {
            const QString text = Plain(button->text());
            if (!text.isEmpty() && text != QStringLiteral("...")) {
                Add({.title = text, .act = [button] { button->click(); }}, button);
            } else if (text.isEmpty() && qobject_cast<QPushButton*>(widget) != nullptr &&
                       !rows.empty()) {
                if (!dialog->inherits("ConfigurePerGame")) {
                    return;
                }
                const QString kept = name;
                Add({.title = L("Use the common setting", "Reprendre le réglage commun"),
                     .detail = rows.back().title,
                     .act = [button] { button->click(); }},
                    button);
                name = kept;
            } else {
                const QString of = name.isEmpty() && !rows.empty() ? rows.back().title : name;
                Add({.title = L("Choose…", "Choisir…"), .detail = of,
                     .act = [button] { button->click(); }},
                    button);
            }
        } else if (auto* const tabs = qobject_cast<QTabWidget*>(widget)) {
            for (int i = 0; i < tabs->count(); ++i) {
                Heading(Plain(tabs->tabText(i)));
                Inside(tabs->widget(i));
            }
        } else if (auto* const stack = qobject_cast<QStackedWidget*>(widget)) {
            if (stack->currentWidget() != nullptr) {
                Inside(stack->currentWidget());
            }
        } else if (auto* const area = qobject_cast<QScrollArea*>(widget)) {
            if (area->widget() != nullptr) {
                Inside(area->widget());
            }
        } else if (auto* const read = qobject_cast<QTextEdit*>(widget)) {
            if (const QString text = read->toPlainText().trimmed(); !text.isEmpty()) {
                rows.push_back({.title = text.left(2500), .heading = true, .note = true});
            }
        } else if (auto* const list = qobject_cast<QAbstractItemView*>(widget)) {
            if (list->model() != nullptr) {
                name.clear();
                Items(list, list->rootIndex());
            }
        } else {
            if (auto* const group = qobject_cast<QGroupBox*>(widget)) {
                name.clear();
                if (group->isCheckable()) {
                    Add({.title = Plain(group->title()),
                         .step = [group](int) { group->setChecked(!group->isChecked()); },
                         .check = group->isChecked() ? 1 : 0},
                        group);
                } else {
                    Heading(Plain(group->title()));
                }
            }
            Inside(widget);
        }
    }

    void Inside(QWidget* widget) {
        if (auto* const area = qobject_cast<QScrollArea*>(widget)) {
            if (area->widget() != nullptr) {
                Inside(area->widget());
            }
        } else if (widget->layout() != nullptr) {
            Look(widget->layout());
        } else {
            for (QObject* const child : widget->children()) {
                if (auto* const part = qobject_cast<QWidget*>(child); part && !part->isWindow()) {
                    Look(part);
                }
            }
        }
    }

    /// A title over nothing says nothing.
    void DropEmptyHeadings() {
        for (size_t i = rows.size(); i-- > 0;) {
            if (rows[i].heading && !rows[i].note &&
                (i + 1 == rows.size() || rows[i + 1].heading)) {
                rows.erase(rows.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
};

/// These have pages of their own in the settings of the home.
bool HasOwnPages(const QWidget* page) {
    const auto is = [](const QWidget* widget) {
        return widget->inherits("ConfigureInputPlayer") || widget->inherits("ConfigureInput") ||
               widget->inherits("ConfigureInputAdvanced") ||
               widget->inherits("ConfigureInputPerGame") ||
               widget->inherits("ConfigureHotkeys");
    };
    return is(page) || std::ranges::any_of(page->findChildren<QWidget*>(), is);
}
} // Anonymous namespace

int DialogPages::Run(HomeView* view, QDialog& dialog, const QString& title) {
    auto* const tabs = dialog.findChild<QTabWidget*>(QStringLiteral("tabWidget"));
    auto* const categories = dialog.findChild<QListWidget*>(QStringLiteral("selectorList"));
    if (view == nullptr || !view->isVisible() || tabs == nullptr) {
        return dialog.exec();
    }
    QEventLoop loop;
    int result = QDialog::Accepted;
    QObject::connect(&dialog, &QDialog::finished, &loop, [&](int code) {
        // One of its buttons closed the window ("reset everything"): out of its pages too.
        result = code;
        view->CloseAllPages();
    });

    const auto whole_window = [&](QWidget* page) {
        if (page != nullptr) {
            tabs->setCurrentWidget(page);
        }
        dialog.exec(); // Its end comes back through finished()
    };
    const auto open_tab = [&, view](QWidget* page, const QString& name) {
        view->Open({
            .title = name,
            .rows =
                [&, page = QPointer{page}] {
                    Finder finder{.view = view, .dialog = &dialog};
                    if (page) {
                        finder.Inside(page);
                    }
                    finder.DropEmptyHeadings();
                    if (finder.rows.empty()) {
                        finder.rows.push_back(
                            {.title = L("Open its window", "Ouvrir sa fenêtre"),
                             .detail = L("This page is a drawing.", "Cette page est un dessin."),
                             .act = [&, page] { whole_window(page); }});
                    }
                    return std::move(finder.rows);
                },
            .wide = true,
        });
    };
    const auto tab_rows = [&] {
        std::vector<Row> rows;
        for (int i = 0; i < tabs->count(); ++i) {
            QWidget* const page = tabs->widget(i);
            if (!HasOwnPages(page) && tabs->isTabVisible(i)) {
                const QString name = Plain(tabs->tabText(i));
                rows.push_back({.title = name, .act = [&, page, name] { open_tab(page, name); }});
            }
        }
        return rows;
    };

    // EDEN_NX2_WINDOW_SHOTS=pages (tests): what the pages say, in the log.
    if (const char* const test = std::getenv("EDEN_NX2_WINDOW_SHOTS");
        test != nullptr && std::string_view{test} == "pages") {
        const auto tell = [&] {
            for (int i = 0; i < tabs->count(); ++i) {
                Finder finder{.view = view, .dialog = &dialog};
                finder.Inside(tabs->widget(i));
                finder.DropEmptyHeadings();
                LOG_INFO(Frontend, "PAGE {} ({} lines)", tabs->tabText(i).toStdString(),
                         finder.rows.size());
                for (const Row& row : finder.rows) {
                    LOG_INFO(Frontend, "  {} {} | {} | {}{}{}{}", row.heading ? "##" : "-",
                             row.title.toStdString(), row.value.left(24).toStdString(),
                             row.detail.left(70).toStdString(),
                             row.check >= 0 ? (row.check ? " [on]" : " [off]") : "",
                             row.level >= 0 ? " [level]" : "", row.off ? " (greyed)" : "");
                }
            }
        };
        for (int i = 0; categories != nullptr && i < categories->count(); ++i) {
            categories->setCurrentRow(i);
            LOG_INFO(Frontend, "CATEGORY {}", categories->item(i)->text().toStdString());
            tell();
        }
        if (categories == nullptr) {
            tell();
        }
    }

    HomeView::Page first{.title = title};
    if (categories != nullptr) {
        first.rows = [&] {
            std::vector<Row> rows;
            for (int i = 0; i < categories->count(); ++i) {
                const auto pages =
                    qvariant_cast<QList<QWidget*>>(categories->item(i)->data(Qt::UserRole));
                if (pages.isEmpty() || std::ranges::all_of(pages, HasOwnPages)) {
                    continue;
                }
                const QString name = Plain(categories->item(i)->text());
                rows.push_back({.title = name, .act = [&, i, name] {
                                    categories->setCurrentRow(i);
                                    auto shown = tab_rows();
                                    if (shown.size() == 1) {
                                        return shown[0].act();
                                    }
                                    view->Open({.title = name, .rows = tab_rows});
                                }});
            }
            return rows;
        };
    } else {
        first.rows = tab_rows;
    }
    first.closed = [&loop] { loop.quit(); };
    view->Open(std::move(first));
    loop.exec();
    QObject::disconnect(&dialog, nullptr, &loop, nullptr);
    return result;
}

namespace {
class WindowTaker : public QObject {
public:
    explicit WindowTaker(HomeView* view_) : QObject{view_}, view{view_} {}

    bool eventFilter(QObject* object, QEvent* event) override {
        // Polish comes once, just before a window is shown for the first time.
        if (event->type() == QEvent::Polish && view->isVisible() && view->isActiveWindow()) {
            if (auto* const box = qobject_cast<QMessageBox*>(object)) {
                if (!view->Asking() && box->checkBox() == nullptr &&
                    box->detailedText().isEmpty()) {
                    Take(box);
                    // Its buttons and their texts are only settled once it is shown.
                    QTimer::singleShot(0, box, [this, box] { Question(box); });
                } else if (!view->Asking()) { // With something to tick, or more to read
                    Take(box);
                    QTimer::singleShot(0, box, [this, box] { Pages(box); });
                }
            } else if (auto* const progress = qobject_cast<QProgressDialog*>(object)) {
                Take(progress);
                Progress(progress);
            } else if (auto* const dialog = qobject_cast<QDialog*>(object);
                       dialog != nullptr && dialog->isWindow() && ShownAsPages(dialog)) {
                Take(dialog);
                QTimer::singleShot(0, dialog, [this, dialog] { Pages(dialog); });
            }
        }
        return false;
    }

private:
    /// Not those that listen to the controllers themselves, that are drawings to point at, or that
    /// already have pages of their own.
    static bool ShownAsPages(const QDialog* dialog) {
        for (const char* const not_this :
             {"QMessageBox", "QFileDialog", "QColorDialog", "QtProfileSelectionDialog",
              "QtControllerSelectorDialog", "RecommendedSettingsDialog", "OverlayDialog",
              "QtSoftwareKeyboardDialog", "QtAmiiboSettingsDialog", "ConfigureDialog",
              "ConfigurePerGame", "ConfigureTouchFromButton", "CalibrationConfigurationDialog",
              "ConfigureDebugController", "ConfigureInputProfileDialog", "ProfileAvatarDialog",
              "SequenceDialog", "Lobby", "ClientRoomWindow", "HostRoomWindow",
              "DirectConnectWindow", "ModerationDialog"}) {
            if (dialog->inherits(not_this)) {
                return false;
            }
        }
        return dialog->findChild<QGraphicsView*>() == nullptr;
    }

    /// It goes on as if it were shown, without a window and without keeping the home from working.
    static void Take(QDialog* dialog) {
        dialog->setAttribute(Qt::WA_DontShowOnScreen);
        dialog->setWindowModality(Qt::NonModal);
    }

    void Question(QMessageBox* box) {
        if (!box->isVisible()) {
            return;
        }
        QStringList names;
        QList<QPointer<QAbstractButton>> buttons;
        int first = 0;
        for (QAbstractButton* const button : box->buttons()) {
            if (button == box->defaultButton()) {
                first = static_cast<int>(names.size());
            }
            names << Plain(button->text());
            buttons << button;
        }
        QString text = box->text();
        if (!box->informativeText().isEmpty()) {
            text += QStringLiteral("\n\n") + box->informativeText();
        }
        if (Qt::mightBeRichText(text)) {
            text = QTextDocumentFragment::fromHtml(text).toPlainText();
        }
        connect(box, &QDialog::finished, view, [view = view] { view->EndAsking(); });
        connect(box, &QObject::destroyed, view, [view = view] { view->EndAsking(); });
        view->Ask(box->windowTitle(), text, names, first,
                  [box = QPointer{box}, buttons](int chosen) {
                      if (!box) {
                          return;
                      }
                      if (chosen < 0) {
                          box->close(); // Only does it when one of its buttons means "no"
                      } else if (chosen < buttons.size() && buttons[chosen]) {
                          buttons[chosen]->click();
                      }
                  });
    }

    void Progress(QProgressDialog* dialog) {
        auto* const timer = new QTimer{dialog};
        auto show = [view = view, dialog, timer, seen = false]() mutable {
            // Closed, but not deleted until later or never: it stayed on the screen (10 %).
            if (seen && !dialog->isVisible()) {
                timer->stop();
                view->SetMessage({});
                return;
            }
            seen = seen || dialog->isVisible();
            const int from = dialog->minimum(), to = std::max(dialog->maximum(), from + 1);
            const QString text =
                QStringLiteral("%1\n%2 %")
                    .arg(dialog->labelText())
                    .arg(std::lround(100.0 * (std::max(dialog->value(), from) - from) / (to - from)));
            view->SetMessage(text);
        };
        connect(timer, &QTimer::timeout, dialog, show);
        connect(dialog, &QObject::destroyed, view, [view = view] { view->SetMessage({}); });
        connect(dialog, &QProgressDialog::finished, timer, [view = view, timer] {
            timer->stop();
            view->SetMessage({});
        });
        timer->start(120);
        show();
    }

    void Pages(QDialog* dialog) {
        if (!dialog->isVisible()) {
            return;
        }
        const int depth = view->PageCount();
        const QPointer<QDialog> shown{dialog};
        view->Open({
            .title = dialog->windowTitle(),
            .rows =
                [view = view, shown] {
                    if (!shown) {
                        return std::vector<Row>{};
                    }
                    Finder finder{.view = view, .dialog = shown, .whole = true};
                    finder.Inside(shown);
                    finder.DropEmptyHeadings();
                    return std::move(finder.rows);
                },
            .closed =
                [shown] {
                    if (shown && shown->isVisible()) { // B: as its cross
                        QTimer::singleShot(0, shown, [shown] {
                            if (shown && shown->isVisible()) {
                                shown->close();
                            }
                        });
                    }
                },
            .wide = true,
        });
        view->ChooseMain();
        // What it says changes by itself: progress, the choices once a scan is over.
        auto* const timer = new QTimer{dialog};
        connect(timer, &QTimer::timeout, dialog, [view = view, depth, dialog, last = 0,
                                                      steps = dialog->inherits("ShaderWarmDialog") ||
                                                              dialog->inherits("InstallDialog")]() mutable {
            if (view->PageCount() == depth + 1 && dialog->isVisible()) {
                view->Reload();
                if (steps && view->RowCount() != last) { // Another step of it
                    last = view->RowCount();
                    view->ChooseMain();
                }
            }
        });
        timer->start(250);
        const auto gone = [view = view, depth] {
            while (view->PageCount() > depth) {
                view->ClosePage();
            }
        };
        connect(dialog, &QDialog::finished, view, gone);
        dialog->installEventFilter(new Hidden{dialog, gone});
    }

    /// Some hide before they are done.
    class Hidden : public QObject {
    public:
        Hidden(QObject* parent, std::function<void()> gone_)
            : QObject{parent}, gone{std::move(gone_)} {}
        bool eventFilter(QObject*, QEvent* event) override {
            if (event->type() == QEvent::Hide && gone) {
                std::exchange(gone, {})();
            }
            return false;
        }
        std::function<void()> gone;
    };

    HomeView* view;
};
} // Anonymous namespace

void DialogPages::TakeWindows(HomeView* view) {
    qApp->installEventFilter(new WindowTaker{view});
}
